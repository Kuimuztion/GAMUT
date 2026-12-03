/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * we_video.c - 自研无声循环视频壁纸解码与 OpenGL 3.3 异步 PBO 渲染管线
 *
 * 零卡顿与低内存架构：
 *   1. 内置 GStreamer playbin3（仅启用视频轨 + avdec 帧线程上限 4），优先直通
 *      NV12/I420 平面格式，彻底省去 CPU YUV->RGB 转换开销。
 *   2. 三缓冲无锁槽位交换（write_idx / ready_idx / read_idx）：解码线程与 GL
 *      主线程仅在纳秒级互斥锁内互换下标，4K 帧拷贝完全零互锁。
 *   3. GPU 侧使用双 PBO 异步 DMA 上传 + BT.709 片元着色器实时转 sRGB 并 cover
 *      等比铺满；首轮自然播完后切段循环 seek 实现无缝衔接。
 */
#include <glib.h>
#include <gst/app/gstappsink.h>
#include <gst/gst.h>
#include <gst/video/video.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "shell_ipc.h"
#include "we_video.h"

/* GStreamer playbin3 flags: 仅启用视频轨，彻底关闭音频与字幕解码 */
#define GST_PLAY_FLAG_VIDEO_ONLY	0x00000001

enum video_pix_fmt {
	VFMT_RGBA	= 0,
	VFMT_I420	= 1,
	VFMT_NV12	= 2,
};

struct video_slot {
	uint8_t			*buf_y;
	uint8_t			*buf_u;
	uint8_t			*buf_v;
	size_t			cap_y;
	size_t			cap_u;
	size_t			cap_v;
	int			width;
	int			height;
	enum video_pix_fmt	fmt;
	uint64_t		seq;
};

/*
 * 三缓冲无阻塞交换：write_idx 归 GStreamer 解码线程独占，read_idx 归 GL 渲染
 * 线程独占，ready_idx 保存最新帧；锁内仅交换下标，杜绝 4K 拷贝互锁掉帧。
 */
struct ms_we_video {
	GstElement		*pipe;
	GstElement		*appsink;
	guint			bus_watch;
	GMutex			lock;
	struct video_slot	slots[3];
	int			write_idx;
	int			ready_idx;
	int			read_idx;
	uint64_t		next_seq;
};

static const char video_vert_src[] =
	"#version 330 core\n"
	"out vec2 v_uv;\n"
	"void main() {\n"
	"  vec2 pos = vec2((gl_VertexID & 1) * 2.0 - 1.0,\n"
	"                  (gl_VertexID & 2) - 1.0);\n"
	"  v_uv = vec2((gl_VertexID & 1) * 1.0,\n"
	"              1.0 - float((gl_VertexID >> 1) & 1));\n"
	"  gl_Position = vec4(pos, 0.0, 1.0);\n"
	"}\n";

/* BT.709 有限范围 YUV(NV12/I420) 转 sRGB 片元着色器，零 CPU 色彩转换开销 */
static const char video_frag_src[] =
	"#version 330 core\n"
	"in vec2 v_uv;\n"
	"out vec4 frag_color;\n"
	"uniform sampler2D u_tex_y;\n"
	"uniform sampler2D u_tex_u;\n"
	"uniform sampler2D u_tex_v;\n"
	"uniform vec2 u_scale;\n"
	"uniform vec2 u_offset;\n"
	"uniform int u_fmt;\n"
	"void main() {\n"
	"  vec2 uv = v_uv * u_scale + u_offset;\n"
	"  if (u_fmt == 0) {\n"
	"    frag_color = vec4(texture(u_tex_y, uv).rgb, 1.0);\n"
	"    return;\n"
	"  }\n"
	"  float y = (texture(u_tex_y, uv).r - 0.062745) * 1.164384;\n"
	"  float u;\n"
	"  float v;\n"
	"  if (u_fmt == 2) {\n"
	"    vec2 c = texture(u_tex_u, uv).rg - 0.5;\n"
	"    u = c.x;\n"
	"    v = c.y;\n"
	"  } else {\n"
	"    u = texture(u_tex_u, uv).r - 0.5;\n"
	"    v = texture(u_tex_v, uv).r - 0.5;\n"
	"  }\n"
	"  vec3 rgb = vec3(y + 1.792741 * v,\n"
	"                  y - 0.213249 * u - 0.532909 * v,\n"
	"                  y + 2.112402 * u);\n"
	"  frag_color = vec4(clamp(rgb, 0.0, 1.0), 1.0);\n"
	"}\n";

static void ensure_gst_initialized(void)
{
	static gsize once = 0;

	if (g_once_init_enter(&once)) {
		gst_init(NULL, NULL);
		g_once_init_leave(&once, 1);
	}
}

static bool ensure_buf(uint8_t **ptr, size_t *cap, size_t need)
{
	uint8_t *tmp;

	if (*cap >= need)
		return true;
	tmp = realloc(*ptr, need);
	if (!tmp)
		return false;
	*ptr = tmp;
	*cap = need;
	return true;
}

static void copy_plane_tight(uint8_t *dst, const uint8_t *src,
			     int row_bytes, int stride, int rows)
{
	int y;

	if (stride == row_bytes) {
		memcpy(dst, src, (size_t)row_bytes * (size_t)rows);
		return;
	}
	for (y = 0; y < rows; ++y)
		memcpy(dst + (size_t)y * (size_t)row_bytes,
		       src + (size_t)y * (size_t)stride, (size_t)row_bytes);
}

/*
 * copy_frame_to_slot - 将 GStreamer 解码帧按紧凑行步长拷贝入独占写槽位
 *
 * 优先走原生 NV12（Y 单通道 + UV 交错双通道）与 I420 三平面路径，避免 CPU
 * 侧色彩空间转换开销；通过 copy_plane_tight 剥离硬件解码器可能附加的对齐填充
 * stride，使后续 PBO DMA 上传无需额外像素解包偏移配置。
 */
static bool copy_frame_to_slot(struct video_slot *sl,
			       const GstVideoInfo *info,
			       GstVideoFrame *frame)
{
	int w = GST_VIDEO_FRAME_WIDTH(frame);
	int h = GST_VIDEO_FRAME_HEIGHT(frame);
	GstVideoFormat fmt = GST_VIDEO_INFO_FORMAT(info);

	if (w <= 0 || h <= 0)
		return false;
	if (fmt == GST_VIDEO_FORMAT_NV12) {
		int cw = (w + 1) / 2;
		int ch = (h + 1) / 2;
		size_t ysz = (size_t)w * (size_t)h;
		size_t uvsz = (size_t)cw * (size_t)ch * 2U;

		if (!ensure_buf(&sl->buf_y, &sl->cap_y, ysz) ||
		    !ensure_buf(&sl->buf_u, &sl->cap_u, uvsz))
			return false;
		copy_plane_tight(sl->buf_y,
				 GST_VIDEO_FRAME_PLANE_DATA(frame, 0),
				 w, GST_VIDEO_FRAME_PLANE_STRIDE(frame, 0), h);
		copy_plane_tight(sl->buf_u,
				 GST_VIDEO_FRAME_PLANE_DATA(frame, 1),
				 cw * 2, GST_VIDEO_FRAME_PLANE_STRIDE(frame, 1),
				 ch);
		sl->width = w;
		sl->height = h;
		sl->fmt = VFMT_NV12;
		return true;
	}
	if (fmt == GST_VIDEO_FORMAT_I420) {
		int cw = (w + 1) / 2;
		int ch = (h + 1) / 2;
		size_t ysz = (size_t)w * (size_t)h;
		size_t uvsz = (size_t)cw * (size_t)ch;

		if (!ensure_buf(&sl->buf_y, &sl->cap_y, ysz) ||
		    !ensure_buf(&sl->buf_u, &sl->cap_u, uvsz) ||
		    !ensure_buf(&sl->buf_v, &sl->cap_v, uvsz))
			return false;
		copy_plane_tight(sl->buf_y,
				 GST_VIDEO_FRAME_PLANE_DATA(frame, 0),
				 w, GST_VIDEO_FRAME_PLANE_STRIDE(frame, 0), h);
		copy_plane_tight(sl->buf_u,
				 GST_VIDEO_FRAME_PLANE_DATA(frame, 1),
				 cw, GST_VIDEO_FRAME_PLANE_STRIDE(frame, 1),
				 ch);
		copy_plane_tight(sl->buf_v,
				 GST_VIDEO_FRAME_PLANE_DATA(frame, 2),
				 cw, GST_VIDEO_FRAME_PLANE_STRIDE(frame, 2),
				 ch);
		sl->width = w;
		sl->height = h;
		sl->fmt = VFMT_I420;
		return true;
	}
	if (fmt == GST_VIDEO_FORMAT_RGBA) {
		size_t rsz = (size_t)w * (size_t)h * 4U;

		if (!ensure_buf(&sl->buf_y, &sl->cap_y, rsz))
			return false;
		copy_plane_tight(sl->buf_y,
				 GST_VIDEO_FRAME_PLANE_DATA(frame, 0),
				 w * 4, GST_VIDEO_FRAME_PLANE_STRIDE(frame, 0),
				 h);
		sl->width = w;
		sl->height = h;
		sl->fmt = VFMT_RGBA;
		return true;
	}
	return false;
}

static GstFlowReturn ingest_sample(struct ms_we_video *v, GstSample *sample)
{
	GstCaps *caps;
	GstBuffer *buf;
	GstVideoInfo info;
	GstVideoFrame frame;
	struct video_slot *sl;
	bool ok;

	if (!sample)
		return GST_FLOW_OK;
	caps = gst_sample_get_caps(sample);
	buf = gst_sample_get_buffer(sample);
	if (!caps || !buf || !gst_video_info_from_caps(&info, caps)) {
		gst_sample_unref(sample);
		return GST_FLOW_OK;
	}
	if (!gst_video_frame_map(&frame, &info, buf, GST_MAP_READ)) {
		gst_sample_unref(sample);
		return GST_FLOW_OK;
	}

	/* 在锁外写入独占的 write_idx 槽位，完全不阻塞 GL 渲染线程 */
	sl = &v->slots[v->write_idx];
	ok = copy_frame_to_slot(sl, &info, &frame);
	gst_video_frame_unmap(&frame);
	gst_sample_unref(sample);

	if (ok) {
		int prev_ready;

		g_mutex_lock(&v->lock);
		sl->seq = ++v->next_seq;
		prev_ready = v->ready_idx;
		v->ready_idx = v->write_idx;
		v->write_idx = prev_ready;
		g_mutex_unlock(&v->lock);
	}
	return GST_FLOW_OK;
}

static GstFlowReturn on_new_preroll(GstAppSink *sink, gpointer data)
{
	return ingest_sample(data, gst_app_sink_pull_preroll(sink));
}

static GstFlowReturn on_new_sample(GstAppSink *sink, gpointer data)
{
	return ingest_sample(data, gst_app_sink_pull_sample(sink));
}

static gboolean on_gst_bus_msg(GstBus *bus, GstMessage *msg, gpointer data)
{
	struct ms_we_video *v = data;

	(void)bus;
	switch (GST_MESSAGE_TYPE(msg)) {
	case GST_MESSAGE_SEGMENT_DONE:
		gst_element_seek(
			v->pipe, 1.0, GST_FORMAT_TIME,
			GST_SEEK_FLAG_SEGMENT | GST_SEEK_FLAG_KEY_UNIT,
			GST_SEEK_TYPE_SET, 0,
			GST_SEEK_TYPE_NONE, GST_CLOCK_TIME_NONE);
		break;
	case GST_MESSAGE_EOS:
		/* 首轮播放完毕后启用段循环，既避免启动跳帧又实现后续无缝循环 */
		gst_element_seek(
			v->pipe, 1.0, GST_FORMAT_TIME,
			GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_SEGMENT |
			GST_SEEK_FLAG_KEY_UNIT,
			GST_SEEK_TYPE_SET, 0,
			GST_SEEK_TYPE_NONE, GST_CLOCK_TIME_NONE);
		break;
	case GST_MESSAGE_ERROR:
		/* 解码出错时立即停管线，避免损坏视频文件持续空转或报错刷屏 */
		gst_element_set_state(v->pipe, GST_STATE_NULL);
		break;
	default:
		break;
	}
	return TRUE;
}

/* 限制软件视频解码器帧线程数，在保证 4K 60fps 流畅的前提下大幅压缩 DPB 内存 */
static void on_deep_element_added(GstBin *bin, GstBin *sub_bin,
				  GstElement *elem, gpointer data)
{
	GstElementFactory *fac;
	const char *fname;

	(void)bin;
	(void)sub_bin;
	(void)data;
	fac = gst_element_get_factory(elem);
	if (!fac)
		return;
	fname = gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(fac));
	if (fname && strncmp(fname, "avdec_", 6) == 0 &&
	    g_object_class_find_property(G_OBJECT_GET_CLASS(elem),
					 "max-threads"))
		g_object_set(elem, "max-threads", 4, NULL);
}

static GstElement *build_video_sink_bin(struct ms_we_video *v)
{
	GstElement *bin = gst_bin_new("ms-vsink-bin");
	GstElement *conv = gst_element_factory_make("videoconvert", NULL);
	GstElement *sink = gst_element_factory_make("appsink", "ms-appsink");
	GstCaps *caps;
	GstPad *pad;
	GstAppSinkCallbacks cbs;

	if (!bin || !conv || !sink) {
		if (bin)
			gst_object_unref(bin);
		if (conv)
			gst_object_unref(conv);
		if (sink)
			gst_object_unref(sink);
		return NULL;
	}

	/* 优先直通 NV12/I420，硬件解码器输出 NV12 时彻底省去 CPU 去交织拷贝 */
	caps = gst_caps_from_string("video/x-raw,format={NV12,I420,RGBA}");
	/*
	 * 已有自研无锁三缓冲槽位，appsink 仅保留 1 帧即可避免重复占用数十 MiB，
	 * 且关闭 QoS 防止微小调度抖动误触发丢关键帧导致肉眼卡顿。
	 */
	g_object_set(sink, "caps", caps, "max-buffers", 1, "qos", FALSE,
		     "drop", TRUE, "sync", TRUE, "emit-signals", FALSE, NULL);
	gst_caps_unref(caps);

	memset(&cbs, 0, sizeof(cbs));
	cbs.new_preroll = on_new_preroll;
	cbs.new_sample = on_new_sample;
	gst_app_sink_set_callbacks(GST_APP_SINK(sink), &cbs, v, NULL);

	gst_bin_add_many(GST_BIN(bin), conv, sink, NULL);
	gst_element_link(conv, sink);
	pad = gst_element_get_static_pad(conv, "sink");
	gst_element_add_pad(bin, gst_ghost_pad_new("sink", pad));
	gst_object_unref(pad);
	v->appsink = sink;
	return bin;
}

struct ms_we_video *ms_we_video_create(const char *video_path)
{
	struct ms_we_video *v;
	char *uri;
	GstElement *vsink;
	GstElement *asink;
	GstBus *bus;

	if (!video_path || !g_file_test(video_path, G_FILE_TEST_IS_REGULAR))
		return NULL;
	ensure_gst_initialized();

	uri = g_filename_to_uri(video_path, NULL, NULL);
	if (!uri)
		return NULL;

	v = g_new0(struct ms_we_video, 1);
	g_mutex_init(&v->lock);
	v->write_idx = 0;
	v->ready_idx = 1;
	v->read_idx = 2;

	v->pipe = gst_element_factory_make("playbin3", "ms-wall-video");
	if (!v->pipe)
		v->pipe = gst_element_factory_make("playbin", "ms-wall-video");
	vsink = build_video_sink_bin(v);
	asink = gst_element_factory_make("fakesink", NULL);
	if (!v->pipe || !vsink || !asink) {
		g_free(uri);
		if (vsink)
			gst_object_unref(vsink);
		if (asink)
			gst_object_unref(asink);
		ms_we_video_destroy(v);
		return NULL;
	}

	g_signal_connect(v->pipe, "deep-element-added",
			 G_CALLBACK(on_deep_element_added), NULL);
	g_object_set(v->pipe, "uri", uri,
		     "flags", GST_PLAY_FLAG_VIDEO_ONLY,
		     "video-sink", vsink, "audio-sink", asink, NULL);
	g_free(uri);

	bus = gst_element_get_bus(v->pipe);
	v->bus_watch = gst_bus_add_watch(bus, on_gst_bus_msg, v);
	gst_object_unref(bus);

	/* 直接进入 PLAYING 态流畅起播，不做启动回跳 seek 杜绝首秒卡顿 */
	gst_element_set_state(v->pipe, GST_STATE_PLAYING);
	return v;
}

void ms_we_video_destroy(struct ms_we_video *v)
{
	int i;

	if (!v)
		return;
	if (v->bus_watch) {
		g_source_remove(v->bus_watch);
		v->bus_watch = 0;
	}
	if (v->pipe) {
		gst_element_set_state(v->pipe, GST_STATE_NULL);
		gst_object_unref(v->pipe);
		v->pipe = NULL;
	}
	g_mutex_clear(&v->lock);
	for (i = 0; i < 3; ++i) {
		free(v->slots[i].buf_y);
		free(v->slots[i].buf_u);
		free(v->slots[i].buf_v);
	}
	g_free(v);
	/* 释放多路 4K 暂存帧后立即把空闲堆页归还内核 */
	ms_trim_heap();
}

bool ms_we_video_has_new_frame(struct ms_we_video *v, uint64_t last_seq)
{
	uint64_t seq;

	if (!v)
		return false;
	g_mutex_lock(&v->lock);
	seq = v->slots[v->ready_idx].seq;
	if (v->slots[v->read_idx].seq > seq)
		seq = v->slots[v->read_idx].seq;
	g_mutex_unlock(&v->lock);
	return seq != 0 && seq != last_seq;
}

static GLuint compile_stage(GLenum type, const char *src)
{
	GLuint sh = glCreateShader(type);
	GLint ok = 0;

	glShaderSource(sh, 1, &src, NULL);
	glCompileShader(sh);
	glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		glDeleteShader(sh);
		return 0;
	}
	return sh;
}

static bool init_video_gl(struct ms_we_video_gl *gl)
{
	GLuint vs;
	GLuint fs;
	GLint ok = 0;

	if (gl->ready)
		return true;
	vs = compile_stage(GL_VERTEX_SHADER, video_vert_src);
	fs = compile_stage(GL_FRAGMENT_SHADER, video_frag_src);
	if (!vs || !fs) {
		if (vs)
			glDeleteShader(vs);
		if (fs)
			glDeleteShader(fs);
		return false;
	}
	gl->prog = glCreateProgram();
	glAttachShader(gl->prog, vs);
	glAttachShader(gl->prog, fs);
	glLinkProgram(gl->prog);
	glDeleteShader(vs);
	glDeleteShader(fs);
	glGetProgramiv(gl->prog, GL_LINK_STATUS, &ok);
	if (!ok) {
		glDeleteProgram(gl->prog);
		gl->prog = 0;
		return false;
	}

	glGenVertexArrays(1, &gl->vao);
	glGenTextures(1, &gl->tex_y);
	glGenTextures(1, &gl->tex_u);
	glGenTextures(1, &gl->tex_v);
	glGenBuffers(2, gl->pbo);

	gl->u_scale = glGetUniformLocation(gl->prog, "u_scale");
	gl->u_offset = glGetUniformLocation(gl->prog, "u_offset");
	gl->u_fmt = glGetUniformLocation(gl->prog, "u_fmt");
	gl->u_tex_y = glGetUniformLocation(gl->prog, "u_tex_y");
	gl->u_tex_u = glGetUniformLocation(gl->prog, "u_tex_u");
	gl->u_tex_v = glGetUniformLocation(gl->prog, "u_tex_v");
	gl->ready = true;
	return true;
}

void ms_we_video_gl_destroy(struct ms_we_video_gl *gl)
{
	if (!gl || !gl->ready)
		return;
	if (gl->pbo[0] || gl->pbo[1])
		glDeleteBuffers(2, gl->pbo);
	if (gl->tex_y)
		glDeleteTextures(1, &gl->tex_y);
	if (gl->tex_u)
		glDeleteTextures(1, &gl->tex_u);
	if (gl->tex_v)
		glDeleteTextures(1, &gl->tex_v);
	if (gl->vao)
		glDeleteVertexArrays(1, &gl->vao);
	if (gl->prog)
		glDeleteProgram(gl->prog);
	memset(gl, 0, sizeof(*gl));
}

static void setup_tex_params(GLuint tex)
{
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

static void alloc_video_textures(struct ms_we_video_gl *gl,
				 const struct video_slot *sl)
{
	int cw = (sl->width + 1) / 2;
	int ch = (sl->height + 1) / 2;

	if (sl->fmt == VFMT_NV12) {
		setup_tex_params(gl->tex_y);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, sl->width, sl->height,
			     0, GL_RED, GL_UNSIGNED_BYTE, NULL);
		setup_tex_params(gl->tex_u);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RG8, cw, ch, 0, GL_RG,
			     GL_UNSIGNED_BYTE, NULL);
	} else if (sl->fmt == VFMT_I420) {
		setup_tex_params(gl->tex_y);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, sl->width, sl->height,
			     0, GL_RED, GL_UNSIGNED_BYTE, NULL);
		setup_tex_params(gl->tex_u);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, cw, ch, 0, GL_RED,
			     GL_UNSIGNED_BYTE, NULL);
		setup_tex_params(gl->tex_v);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, cw, ch, 0, GL_RED,
			     GL_UNSIGNED_BYTE, NULL);
	} else {
		setup_tex_params(gl->tex_y);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, sl->width, sl->height,
			     0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	}
	gl->tex_w = sl->width;
	gl->tex_h = sl->height;
	gl->tex_fmt = (int)sl->fmt;
}

/*
 * upload_planes_pbo - 使用双 PBO 乒乓映射将解码平面异步 DMA 上传到 GPU 纹理
 *
 * 每帧轮换 pbo_idx 并调用 glBufferData(NULL) 孤立旧缓冲，再以
 * GL_MAP_UNSYNCHRONIZED_BIT 零等待写入各平面连续布局，消除 4K60 视频上传
 * 引起的渲染线程管线停顿；若少数驱动映射失败则回退到同步 glTexSubImage2D。
 */
static void upload_planes_pbo(struct ms_we_video_gl *gl,
			      const struct video_slot *sl)
{
	int cw = (sl->width + 1) / 2;
	int ch = (sl->height + 1) / 2;
	size_t ysz = (sl->fmt == VFMT_RGBA) ?
		     (size_t)sl->width * (size_t)sl->height * 4U :
		     (size_t)sl->width * (size_t)sl->height;
	size_t uvsz = (sl->fmt == VFMT_NV12) ?
		      (size_t)cw * (size_t)ch * 2U :
		      ((sl->fmt == VFMT_I420) ?
		       (size_t)cw * (size_t)ch : 0U);
	size_t total = (sl->fmt == VFMT_I420) ?
		       (ysz + uvsz * 2U) : (ysz + uvsz);
	GLuint pbo = gl->pbo[gl->pbo_idx];
	uint8_t *dst;

	gl->pbo_idx ^= 1;
	glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo);
	glBufferData(GL_PIXEL_UNPACK_BUFFER, (GLsizeiptr)total,
		     NULL, GL_STREAM_DRAW);
	dst = glMapBufferRange(GL_PIXEL_UNPACK_BUFFER, 0, (GLsizeiptr)total,
			       GL_MAP_WRITE_BIT |
			       GL_MAP_INVALIDATE_BUFFER_BIT |
			       GL_MAP_UNSYNCHRONIZED_BIT);
	if (dst) {
		memcpy(dst, sl->buf_y, ysz);
		if (sl->fmt == VFMT_NV12) {
			memcpy(dst + ysz, sl->buf_u, uvsz);
		} else if (sl->fmt == VFMT_I420) {
			memcpy(dst + ysz, sl->buf_u, uvsz);
			memcpy(dst + ysz + uvsz, sl->buf_v, uvsz);
		}
		glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER);
		if (sl->fmt == VFMT_NV12) {
			glBindTexture(GL_TEXTURE_2D, gl->tex_y);
			glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, sl->width,
					sl->height, GL_RED, GL_UNSIGNED_BYTE,
					(const void *)0);
			glBindTexture(GL_TEXTURE_2D, gl->tex_u);
			glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, cw, ch,
					GL_RG, GL_UNSIGNED_BYTE,
					(const void *)(uintptr_t)ysz);
		} else if (sl->fmt == VFMT_I420) {
			glBindTexture(GL_TEXTURE_2D, gl->tex_y);
			glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, sl->width,
					sl->height, GL_RED, GL_UNSIGNED_BYTE,
					(const void *)0);
			glBindTexture(GL_TEXTURE_2D, gl->tex_u);
			glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, cw, ch,
					GL_RED, GL_UNSIGNED_BYTE,
					(const void *)(uintptr_t)ysz);
			glBindTexture(GL_TEXTURE_2D, gl->tex_v);
			glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, cw, ch,
					GL_RED, GL_UNSIGNED_BYTE,
					(const void *)(uintptr_t)(ysz + uvsz));
		} else {
			glBindTexture(GL_TEXTURE_2D, gl->tex_y);
			glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, sl->width,
					sl->height, GL_RGBA, GL_UNSIGNED_BYTE,
					(const void *)0);
		}
		glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
		return;
	}
	glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);

	/* 极少数驱动不支持 MapBufferRange 时的同步回退路径 */
	if (sl->fmt == VFMT_NV12) {
		glBindTexture(GL_TEXTURE_2D, gl->tex_y);
		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, sl->width, sl->height,
				GL_RED, GL_UNSIGNED_BYTE, sl->buf_y);
		glBindTexture(GL_TEXTURE_2D, gl->tex_u);
		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, cw, ch,
				GL_RG, GL_UNSIGNED_BYTE, sl->buf_u);
	} else if (sl->fmt == VFMT_I420) {
		glBindTexture(GL_TEXTURE_2D, gl->tex_y);
		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, sl->width, sl->height,
				GL_RED, GL_UNSIGNED_BYTE, sl->buf_y);
		glBindTexture(GL_TEXTURE_2D, gl->tex_u);
		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, cw, ch,
				GL_RED, GL_UNSIGNED_BYTE, sl->buf_u);
		glBindTexture(GL_TEXTURE_2D, gl->tex_v);
		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, cw, ch,
				GL_RED, GL_UNSIGNED_BYTE, sl->buf_v);
	} else {
		glBindTexture(GL_TEXTURE_2D, gl->tex_y);
		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, sl->width, sl->height,
				GL_RGBA, GL_UNSIGNED_BYTE, sl->buf_y);
	}
}

static void upload_video_planes(struct ms_we_video *v,
				struct ms_we_video_gl *gl)
{
	const struct video_slot *sl;

	/* 纳秒级锁内交换 read_idx 与 ready_idx，随后的 DMA 上传完全无锁 */
	g_mutex_lock(&v->lock);
	if (v->slots[v->ready_idx].seq > v->slots[v->read_idx].seq) {
		int prev_read = v->read_idx;

		v->read_idx = v->ready_idx;
		v->ready_idx = prev_read;
	}
	sl = &v->slots[v->read_idx];
	g_mutex_unlock(&v->lock);

	if (sl->seq == 0 || sl->seq == gl->last_seq ||
	    sl->width <= 0 || sl->height <= 0)
		return;

	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
	if (gl->tex_w != sl->width || gl->tex_h != sl->height ||
	    gl->tex_fmt != (int)sl->fmt)
		alloc_video_textures(gl, sl);
	upload_planes_pbo(gl, sl);
	gl->last_seq = sl->seq;
}

void ms_we_video_render(struct ms_we_video *v, struct ms_we_video_gl *gl,
			int view_w, int view_h)
{
	float sx = 1.0f;
	float sy = 1.0f;
	float ox = 0.0f;
	float oy = 0.0f;

	if (!v || !gl || view_w <= 0 || view_h <= 0)
		return;
	if (!init_video_gl(gl))
		return;

	upload_video_planes(v, gl);
	glViewport(0, 0, view_w, view_h);
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_BLEND);
	glClearColor(0.06f, 0.07f, 0.09f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	if (gl->tex_w <= 0 || gl->tex_h <= 0)
		return;

	/* 等比 cover 裁剪：任意宽高比显示器均铺满无黑边、无拉伸 */
	{
		float va = (float)gl->tex_w / (float)gl->tex_h;
		float sa = (float)view_w / (float)view_h;

		if (va > sa) {
			sx = sa / va;
			ox = (1.0f - sx) * 0.5f;
		} else {
			sy = va / sa;
			oy = (1.0f - sy) * 0.5f;
		}
	}

	glUseProgram(gl->prog);
	glUniform2f(gl->u_scale, sx, sy);
	glUniform2f(gl->u_offset, ox, oy);
	glUniform1i(gl->u_fmt, gl->tex_fmt);

	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, gl->tex_y);
	glUniform1i(gl->u_tex_y, 0);
	glActiveTexture(GL_TEXTURE1);
	glBindTexture(GL_TEXTURE_2D, gl->tex_u);
	glUniform1i(gl->u_tex_u, 1);
	glActiveTexture(GL_TEXTURE2);
	glBindTexture(GL_TEXTURE_2D, gl->tex_v);
	glUniform1i(gl->u_tex_v, 2);

	glBindVertexArray(gl->vao);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	glBindVertexArray(0);
	glUseProgram(0);
}
