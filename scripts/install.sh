#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Kuimuztion
#
# install.sh - Material Shell (gamut) 跨发行版一键拉取依赖、编译、整机安装与立即应用脚本
#
# 支持发行版与包管理器：
#   - Arch Linux 系 (Arch / CachyOS / EndeavourOS / Manjaro / Garuda / Artix ...) -> pacman
#   - RHEL / Fedora 系 (Fedora / RHEL / CentOS / Rocky / Alma / Nobara / Bazzite ...) -> dnf5 / dnf
#   - Ubuntu / Debian 系 (Ubuntu / Debian / Mint / Pop!_OS / Kali / Zorin / Deepin ...) -> apt
#   - Gentoo 系 (Gentoo / Funtoo / Calculate ...) -> emerge
#   - openSUSE / SUSE 系 (Tumbleweed / Leap / SLES ...) -> zypper
#   - Void Linux -> xbps-install
#   - Alpine Linux -> apk
#   - Solus -> eopkg
#   - 未知发行版：自动提示用户手动输入当前系统的包管理器名称（如 dnf / apt / pacman / emerge）

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"

PREFIX="/usr/local"
PKG_MGR=""
DISTRO_ID=""
DISTRO_NAME=""
OS_RELEASE_FILE="/etc/os-release"
DRY_RUN=0
SKIP_DEPS=0
NO_APPLY=0
SETUP_SUDO=0
AUTO_YES=0

usage() {
	cat <<'EOF'
Material Shell (gamut) 跨发行版一键编译安装与整机应用脚本

用法:
  ./scripts/install.sh [选项]

选项:
  --prefix <路径>      安装前缀目录（默认: /usr/local，安装至 /usr/local/bin/gamut）
  --pkg-mgr <名称>     手动指定包管理器（pacman/dnf/dnf5/apt/emerge/zypper/xbps-install/apk/eopkg）
  --skip-deps          跳过依赖安装，直接编译安装并应用
  --no-apply           仅编译与安装，不部署配置也不启动顶栏与壳层守护
  --setup-sudo         同步执行 scripts/setup-pkg-sudo.sh 配置软件中心免密权限
  -y, --yes            依赖安装阶段跳过确认提示（无人值守模式）
  --dry-run            仅模拟打印完整检测结果与将执行的命令，不改动系统
  --os-release <文件>  测试用：指定替代 /etc/os-release 的发行版识别文件
  -h, --help           显示本帮助信息
EOF
}

log_info() {
	printf '\033[1;36m[Material Shell]\033[0m %s\n' "$*"
}

log_ok() {
	printf '\033[1;32m[完成]\033[0m %s\n' "$*"
}

log_warn() {
	printf '\033[1;33m[提示]\033[0m %s\n' "$*" >&2
}

log_err() {
	printf '\033[1;31m[错误]\033[0m %s\n' "$*" >&2
}

run_cmd() {
	if [[ "${DRY_RUN}" -eq 1 ]]; then
		printf '  [DRY-RUN] %s\n' "$*"
		return 0
	fi
	"$@"
}

run_root() {
	if [[ "${EUID}" -eq 0 ]]; then
		run_cmd "$@"
	elif command -v sudo >/dev/null 2>&1; then
		run_cmd sudo "$@"
	elif command -v doas >/dev/null 2>&1; then
		run_cmd doas "$@"
	else
		log_err "需要 root 权限执行: $*（未找到 sudo 或 doas）"
		return 1
	fi
}

parse_args() {
	while [[ $# -gt 0 ]]; do
		case "$1" in
		--prefix)
			PREFIX="${2:?--prefix 需要目录参数}"
			shift 2
			;;
		--pkg-mgr)
			PKG_MGR="${2:?--pkg-mgr 需要包管理器名称}"
			shift 2
			;;
		--skip-deps)
			SKIP_DEPS=1
			shift
			;;
		--no-apply)
			NO_APPLY=1
			shift
			;;
		--setup-sudo)
			SETUP_SUDO=1
			shift
			;;
		-y|--yes)
			AUTO_YES=1
			shift
			;;
		--dry-run)
			DRY_RUN=1
			shift
			;;
		--os-release)
			OS_RELEASE_FILE="${2:?--os-release 需要文件路径}"
			shift 2
			;;
		-h|--help)
			usage
			exit 0
			;;
		*)
			log_err "未知选项: $1"
			usage >&2
			exit 2
			;;
		esac
	done
}

# 将用户输入的别名统一归一化为受支持的包管理器标识
normalize_pkg_mgr() {
	local raw="${1,,}"
	raw="${raw#"${raw%%[![:space:]]*}"}"
	raw="${raw%"${raw##*[![:space:]]}"}"

	case "${raw}" in
	pacman|yay|paru|arch|archlinux)
		echo "pacman"
		;;
	dnf5)
		echo "dnf5"
		;;
	dnf|yum|rhel|fedora|centos|rocky|almalinux)
		if command -v dnf5 >/dev/null 2>&1 && [[ "${raw}" != "yum" ]]; then
			echo "dnf5"
		else
			echo "dnf"
		fi
		;;
	apt|apt-get|dpkg|ubuntu|debian)
		echo "apt"
		;;
	emerge|portage|gentoo)
		echo "emerge"
		;;
	zypper|suse|opensuse)
		echo "zypper"
		;;
	xbps|xbps-install|void)
		echo "xbps-install"
		;;
	apk|alpine)
		echo "apk"
		;;
	eopkg|solus)
		echo "eopkg"
		;;
	*)
		echo ""
		;;
	esac
}

# 解析 /etc/os-release 中的 ID 与 ID_LIKE 自动映射对应发行版系的包管理器
detect_distro_auto() {
	local id=""
	local id_like=""
	local pretty=""
	local tokens=""
	local tok=""

	if [[ ! -r "${OS_RELEASE_FILE}" ]]; then
		return 1
	fi

	while IFS='=' read -r k v; do
		v="${v%\"}"
		v="${v#\"}"
		v="${v%\'}"
		v="${v#\'}"
		case "${k}" in
		ID) id="${v,,}" ;;
		ID_LIKE) id_like="${v,,}" ;;
		PRETTY_NAME) pretty="${v}" ;;
		esac
	done <"${OS_RELEASE_FILE}"

	DISTRO_ID="${id}"
	DISTRO_NAME="${pretty:-${id}}"
	tokens="${id} ${id_like}"

	for tok in ${tokens}; do
		case "${tok}" in
		arch|archlinux|cachyos|endeavouros|manjaro|garuda|artix|blackarch|archcraft|arcolinux|steamos)
			PKG_MGR="pacman"
			return 0
			;;
		fedora|rhel|centos|rocky|almalinux|ol|nobara|bazzite|ultramarine|eurolinux|miraclelinux|scientific)
			if command -v dnf5 >/dev/null 2>&1; then
				PKG_MGR="dnf5"
			else
				PKG_MGR="dnf"
			fi
			return 0
			;;
		ubuntu|debian|linuxmint|pop|kali|zorin|elementary|neon|mx|raspbian|deepin|devuan|antix|lmde)
			PKG_MGR="apt"
			return 0
			;;
		gentoo|funtoo|calculate)
			PKG_MGR="emerge"
			return 0
			;;
		opensuse*|suse|sles|sled|tumbleweed|leap)
			PKG_MGR="zypper"
			return 0
			;;
		void)
			PKG_MGR="xbps-install"
			return 0
			;;
		alpine)
			PKG_MGR="apk"
			return 0
			;;
		solus)
			PKG_MGR="eopkg"
			return 0
			;;
		esac
	done
	return 1
}

# 仅在自动检测发行版失败时提示用户输入当前系统的包管理器名称
prompt_pkg_mgr_fallback() {
	local input=""
	local norm=""

	log_warn "未能从 ${OS_RELEASE_FILE} 自动识别当前 Linux 发行版。"
	while true; do
		if ! read -r -p "请手动输入当前系统使用的包管理器名称（如 dnf / apt / pacman / emerge / zypper / xbps-install / apk / eopkg）: " input; then
			log_err "读取输入失败，可通过 --pkg-mgr <名称> 参数指定包管理器。"
			exit 1
		fi
		norm="$(normalize_pkg_mgr "${input}")"
		if [[ -n "${norm}" ]]; then
			PKG_MGR="${norm}"
			log_info "已按用户输入选用包管理器: ${PKG_MGR}"
			return 0
		fi
		log_warn "暂不支持的包管理器 '${input}'，请重新输入受支持名称。"
	done
}

install_deps_pacman() {
	local pkgs=(
		base-devel pkgconf git
		wayland wayland-protocols
		gtk4 gtk4-layer-shell gdk-pixbuf2 librsvg glib2 libepoxy
		gstreamer gst-plugins-base gst-plugins-good
		lz4 json-glib libpng
		waybar swaybg mako kitty imagemagick wl-clipboard
		playerctl wireplumber libpulse networkmanager bluez bluez-utils
		ttf-roboto noto-fonts-cjk ttf-cascadia-code
	)
	local flags=(-Sy --needed)
	[[ "${AUTO_YES}" -eq 1 ]] && flags+=(--noconfirm)

	log_info "使用 pacman 安装 Arch Linux 系编译与运行依赖..."
	run_root pacman "${flags[@]}" "${pkgs[@]}"
}

install_deps_dnf() {
	local mgr="${PKG_MGR}"
	local pkgs=(
		gcc make pkgconf-pkg-config
		wayland-devel wayland-protocols-devel
		gtk4-devel gtk4-layer-shell-devel gdk-pixbuf2-devel librsvg2
		glib2-devel
		libepoxy-devel gstreamer1-devel gstreamer1-plugins-base-devel
		gstreamer1-plugins-good lz4-devel json-glib-devel libpng-devel
		waybar swaybg mako kitty ImageMagick wl-clipboard
		playerctl wireplumber pulseaudio-utils NetworkManager bluez
		google-roboto-fonts google-noto-sans-cjk-vf-fonts
		cascadia-code-fonts
	)
	local flags=(install)
	[[ "${AUTO_YES}" -eq 1 ]] && flags+=(-y)

	# RHEL / Rocky / Alma / CentOS 提示启用 EPEL 与 CRB 仓库以获取 Wayland/GTK4 开发包
	case "${DISTRO_ID}" in
	rhel|centos|rocky|almalinux|ol)
		log_warn "检测到企业级 RHEL 系发行版，请确保已启用 EPEL 与 CRB 仓库（dnf install epel-release && dnf config-manager --set-enabled crb）。"
		;;
	esac

	local skip_flag="--skip-broken"
	[[ "${mgr}" == "dnf5" ]] && skip_flag="--skip-unavailable"

	log_info "使用 ${mgr} 安装 RHEL / Fedora 系编译与运行依赖..."
	run_root "${mgr}" "${flags[@]}" "${skip_flag}" "${pkgs[@]}" || \
		run_root "${mgr}" "${flags[@]}" "${pkgs[@]}"
}

install_deps_apt() {
	local pkgs=(
		build-essential pkg-config
		wayland-protocols libwayland-dev libwayland-bin
		libgtk-4-dev libgtk4-layer-shell-dev libgdk-pixbuf-2.0-dev
		librsvg2-common libglib2.0-dev libepoxy-dev
		libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev
		gstreamer1.0-plugins-good liblz4-dev libjson-glib-dev libpng-dev
		waybar swaybg mako-notifier kitty imagemagick wl-clipboard
		playerctl wireplumber pulseaudio-utils network-manager bluez
		fonts-roboto fonts-noto-cjk fonts-cascadia-code
	)
	local flags=(install)
	[[ "${AUTO_YES}" -eq 1 ]] && flags+=(-y)

	log_info "使用 apt 安装 Ubuntu / Debian 系编译与运行依赖..."
	run_root apt-get update
	if [[ "${DRY_RUN}" -eq 0 ]] && ! apt-cache show libgtk4-layer-shell-dev >/dev/null 2>&1; then
		log_warn "当前软件源未收录 libgtk4-layer-shell-dev（较旧 LTS 版本常见），请从上游源码编译安装 gtk4-layer-shell 后重新运行 --skip-deps。"
	fi
	run_root apt-get "${flags[@]}" "${pkgs[@]}"
}

install_deps_emerge() {
	local pkgs=(
		dev-build/make virtual/pkgconfig
		dev-libs/wayland dev-libs/wayland-protocols
		gui-libs/gtk gui-libs/gtk4-layer-shell
		x11-libs/gdk-pixbuf gnome-base/librsvg dev-libs/glib
		media-libs/libepoxy
		media-libs/gstreamer media-libs/gst-plugins-base
		media-libs/gst-plugins-good app-arch/lz4 dev-libs/json-glib
		media-libs/libpng
		gui-apps/waybar gui-apps/swaybg gui-apps/mako x11-terms/kitty
		media-gfx/imagemagick gui-apps/wl-clipboard
		media-sound/playerctl media-video/wireplumber
		net-misc/networkmanager net-wireless/bluez
		media-fonts/roboto media-fonts/noto-cjk
		media-fonts/cascadia-code
	)
	local flags=(--noreplace --changed-use)
	[[ "${AUTO_YES}" -eq 0 ]] && flags+=(--ask)

	log_info "使用 emerge 安装 Gentoo 系编译与运行依赖（如缺 gui-libs/gtk4-layer-shell 请启用 GURU overlay）..."
	run_root emerge "${flags[@]}" "${pkgs[@]}"
}

install_deps_zypper() {
	local pkgs=(
		gcc make pkg-config
		wayland-devel wayland-protocols-devel
		gtk4-devel gtk4-layer-shell-devel gdk-pixbuf-devel
		gdk-pixbuf-loader-rsvg glib2-devel
		libepoxy-devel gstreamer-devel gstreamer-plugins-base-devel
		gstreamer-plugins-good liblz4-devel json-glib-devel
		libpng16-devel
		waybar swaybg mako kitty ImageMagick wl-clipboard
		playerctl wireplumber pulseaudio-utils NetworkManager bluez
		google-roboto-fonts google-noto-sans-cjk-fonts
		cascadia-code-fonts
	)
	local flags=(install)
	[[ "${AUTO_YES}" -eq 1 ]] && flags+=(-y)

	log_info "使用 zypper 安装 openSUSE 系编译与运行依赖..."
	run_root zypper "${flags[@]}" "${pkgs[@]}"
}

install_deps_xbps() {
	local pkgs=(
		base-devel pkg-config
		wayland-devel wayland-protocols
		gtk4-devel gtk4-layer-shell-devel gdk-pixbuf-devel librsvg
		glib-devel
		libepoxy-devel gstreamer1-devel gst-plugins-base1-devel
		gst-plugins-good1 lz4-devel json-glib-devel libpng-devel
		Waybar swaybg mako kitty ImageMagick wl-clipboard
		playerctl wireplumber pulseaudio-utils NetworkManager bluez
		font-roboto-ttf noto-fonts-cjk font-cascadia-code-ttf
	)
	local flags=(-Su)
	[[ "${AUTO_YES}" -eq 1 ]] && flags+=(-y)

	log_info "使用 xbps-install 安装 Void Linux 编译与运行依赖..."
	run_root xbps-install "${flags[@]}" "${pkgs[@]}"
}

install_deps_apk() {
	local pkgs=(
		build-base pkgconf
		wayland-dev wayland-protocols
		gtk4.0-dev gtk4-layer-shell-dev gdk-pixbuf-dev librsvg glib-dev
		libepoxy-dev gstreamer-dev gst-plugins-base-dev
		gst-plugins-good lz4-dev json-glib-dev libpng-dev
		waybar swaybg mako kitty imagemagick wl-clipboard
		playerctl wireplumber pulseaudio-utils networkmanager bluez
		font-roboto font-noto-cjk font-cascadia-code
	)

	log_info "使用 apk 安装 Alpine Linux 编译与运行依赖..."
	run_root apk add --no-cache "${pkgs[@]}"
}

install_deps_eopkg() {
	local pkgs=(
		system.devel pkg-config
		wayland-devel wayland-protocols-devel
		libgtk-4-devel gtk4-layer-shell-devel gdk-pixbuf-devel librsvg
		glib2-devel libepoxy-devel gstreamer-1.0-devel
		gstreamer-1.0-plugins-base-devel gstreamer-1.0-plugins-good
		lz4-devel json-glib-devel libpng-devel
		waybar swaybg mako kitty imagemagick wl-clipboard
		playerctl wireplumber pulseaudio network-manager bluez
		font-roboto-ttf noto-sans-cjk-ttf font-cascadia-code-ttf
	)
	local flags=(install)
	[[ "${AUTO_YES}" -eq 1 ]] && flags+=(-y)

	log_info "使用 eopkg 安装 Solus 编译与运行依赖..."
	run_root eopkg "${flags[@]}" "${pkgs[@]}"
}

install_dependencies() {
	case "${PKG_MGR}" in
	pacman)       install_deps_pacman ;;
	dnf|dnf5)     install_deps_dnf ;;
	apt)          install_deps_apt ;;
	emerge)       install_deps_emerge ;;
	zypper)       install_deps_zypper ;;
	xbps-install) install_deps_xbps ;;
	apk)          install_deps_apk ;;
	eopkg)        install_deps_eopkg ;;
	*)
		log_err "不支持的包管理器: ${PKG_MGR}"
		exit 1
		;;
	esac
}

ensure_material_icons_font() {
	local font_dir="${XDG_DATA_HOME:-${HOME}/.local/share}/fonts/material-icons"
	local font_file="${font_dir}/MaterialIconsRound-Regular.otf"
	local url="https://github.com/google/material-design-icons/raw/master/font/MaterialIconsRound-Regular.otf"

	local families=""

	if command -v fc-list >/dev/null 2>&1; then
		families="$(fc-list : family 2>/dev/null || true)"
		if grep -qi "Material Icons Round" <<<"${families}"; then
			log_ok "检测到系统已安装 Material Icons Round 字体。"
			return 0
		fi
	fi
	if [[ -f "${font_file}" ]]; then
		return 0
	fi
	log_info "未检测到 Material Icons Round 图标字体，尝试拉取至用户字体目录..."
	if [[ "${DRY_RUN}" -eq 1 ]]; then
		printf '  [DRY-RUN] mkdir -p %s && curl -fsSL %s -o %s && fc-cache -f\n' \
			"${font_dir}" "${url}" "${font_file}"
		return 0
	fi
	mkdir -p "${font_dir}"
	if command -v curl >/dev/null 2>&1 && \
	   curl -fsSL --connect-timeout 8 --max-time 30 "${url}" -o "${font_file}.tmp"; then
		mv -f "${font_file}.tmp" "${font_file}"
		command -v fc-cache >/dev/null 2>&1 && fc-cache -f "${font_dir}" >/dev/null 2>&1 || true
		log_ok "已安装 Material Icons Round 字体至 ${font_file}"
	else
		rm -f "${font_file}.tmp"
		log_warn "离线或网络受限，未能自动下载 Material Icons Round 字体；可稍后手动放入 ${font_dir}。"
	fi
}

build_and_install() {
	local jobs
	jobs="$(nproc 2>/dev/null || echo 4)"

	log_info "正在编译 Material Shell (gamut)，并行线程数: ${jobs}..."
	run_cmd make -C "${PROJECT_DIR}" -j"${jobs}"

	log_info "正在安装 gamut 至整机前缀: ${PREFIX}..."
	if [[ -w "${PREFIX}" || ( ! -e "${PREFIX}" && -w "$(dirname "${PREFIX}")" ) ]]; then
		run_cmd make -C "${PROJECT_DIR}" PREFIX="${PREFIX}" install
	else
		run_root make -C "${PROJECT_DIR}" PREFIX="${PREFIX}" install
	fi

	# 刷新系统桌面菜单与图标主题缓存
	if [[ "${DRY_RUN}" -eq 0 ]]; then
		if command -v update-desktop-database >/dev/null 2>&1; then
			if [[ -w "${PREFIX}/share/applications" ]]; then
				update-desktop-database "${PREFIX}/share/applications" >/dev/null 2>&1 || true
			else
				run_root update-desktop-database "${PREFIX}/share/applications" >/dev/null 2>&1 || true
			fi
		fi
		if command -v gtk-update-icon-cache >/dev/null 2>&1 && \
		   [[ -d "${PREFIX}/share/icons/hicolor" ]]; then
			if [[ -w "${PREFIX}/share/icons/hicolor" ]]; then
				gtk-update-icon-cache -q -t -f "${PREFIX}/share/icons/hicolor" >/dev/null 2>&1 || true
			else
				run_root gtk-update-icon-cache -q -t -f "${PREFIX}/share/icons/hicolor" >/dev/null 2>&1 || true
			fi
		fi
	fi
	log_ok "gamut 已安装至 ${PREFIX}/bin/gamut"
}

deploy_bundled_assets() {
	local cfg_root="${XDG_CONFIG_HOME:-${HOME}/.config}"
	local kitty_dir="${cfg_root}/kitty"
	local wall_dir="${HOME}/Pictures/Wallpapers"
	local src_kitty="${PROJECT_DIR}/data/kitty"
	local src_wall="${PROJECT_DIR}/data/wallpapers/default.png"
	local dst_wall="${wall_dir}/default.png"

	if [[ -f "${src_kitty}/kitty.conf" && -f "${src_kitty}/theme.conf" ]]; then
		log_info "正在部署 Kitty 终端外观配置（Cascadia Code + 半透明磨砂 + Catppuccin Mocha）..."
		if [[ "${DRY_RUN}" -eq 1 ]]; then
			printf '  [DRY-RUN] install -Dm644 %s/kitty.conf %s/kitty.conf\n' \
				"${src_kitty}" "${kitty_dir}"
			printf '  [DRY-RUN] install -Dm644 %s/theme.conf %s/theme.conf\n' \
				"${src_kitty}" "${kitty_dir}"
		else
			mkdir -p "${kitty_dir}"
			if [[ ! -f "${kitty_dir}/kitty.conf" ]]; then
				install -Dm644 "${src_kitty}/kitty.conf" "${kitty_dir}/kitty.conf"
				install -Dm644 "${src_kitty}/theme.conf" "${kitty_dir}/theme.conf"
			elif ! grep -q "include theme.conf" "${kitty_dir}/kitty.conf" 2>/dev/null; then
				if [[ ! -f "${kitty_dir}/kitty.conf.pre-gamut.bak" ]]; then
					cp -a "${kitty_dir}/kitty.conf" "${kitty_dir}/kitty.conf.pre-gamut.bak"
					log_warn "已备份原有 kitty.conf 至 ${kitty_dir}/kitty.conf.pre-gamut.bak"
				fi
				install -Dm644 "${src_kitty}/kitty.conf" "${kitty_dir}/kitty.conf"
				install -Dm644 "${src_kitty}/theme.conf" "${kitty_dir}/theme.conf"
			elif [[ ! -f "${kitty_dir}/theme.conf" ]]; then
				install -Dm644 "${src_kitty}/theme.conf" "${kitty_dir}/theme.conf"
			fi
		fi
	fi

	if [[ -f "${src_wall}" ]]; then
		log_info "正在部署默认静态壁纸至 ${dst_wall}..."
		if [[ "${DRY_RUN}" -eq 1 ]]; then
			printf '  [DRY-RUN] install -Dm644 %s %s\n' "${src_wall}" "${dst_wall}"
		elif [[ ! -f "${dst_wall}" ]]; then
			install -Dm644 "${src_wall}" "${dst_wall}"
		fi
	fi
}

ensure_niri_autostart() {
	local bin="$1"
	local cfg_root="${XDG_CONFIG_HOME:-${HOME}/.config}"
	local niri_cfg="${cfg_root}/niri/config.kdl"
	local def_wall="${HOME}/Pictures/Wallpapers/default.png"
	local need_inc=0
	local need_wb=0
	local need_sd=0
	local need_swaybg=0

	[[ -f "${niri_cfg}" ]] || return 0
	grep -q 'include "material-shell.kdl"' "${niri_cfg}" 2>/dev/null || need_inc=1
	grep -q 'spawn-at-startup "waybar"' "${niri_cfg}" 2>/dev/null || need_wb=1
	grep -q -- '--shell-daemon' "${niri_cfg}" 2>/dev/null || need_sd=1
	if [[ -f "${def_wall}" ]] && ! grep -q 'swaybg' "${niri_cfg}" 2>/dev/null; then
		need_swaybg=1
	fi

	if [[ "${need_inc}" -eq 0 && "${need_wb}" -eq 0 && \
	      "${need_sd}" -eq 0 && "${need_swaybg}" -eq 0 ]]; then
		return 0
	fi

	log_info "正在为现有 ~/.config/niri/config.kdl 补充 Material Shell 自启与主题引入..."
	if [[ "${DRY_RUN}" -eq 1 ]]; then
		printf '  [DRY-RUN] patch %s (waybar=%d shell-daemon=%d swaybg=%d include=%d)\n' \
			"${niri_cfg}" "${need_wb}" "${need_sd}" "${need_swaybg}" "${need_inc}"
		return 0
	fi

	if [[ ! -f "${niri_cfg}.pre-gamut.bak" ]]; then
		cp -a "${niri_cfg}" "${niri_cfg}.pre-gamut.bak"
		log_warn "已备份原有 Niri 配置至 ${niri_cfg}.pre-gamut.bak"
	fi
	{
		printf '\n// Added by Material Shell (gamut) installer\n'
		[[ "${need_wb}" -eq 1 ]] && printf 'spawn-at-startup "waybar"\n'
		[[ "${need_swaybg}" -eq 1 ]] && \
			printf 'spawn-at-startup "swaybg" "-m" "fill" "-i" "%s"\n' "${def_wall}"
		[[ "${need_sd}" -eq 1 ]] && \
			printf 'spawn-at-startup "%s" "--shell-daemon"\n' "${bin}"
		[[ "${need_inc}" -eq 1 ]] && printf 'include "material-shell.kdl"\n'
	} >>"${niri_cfg}"
}

apply_shell_now() {
	local bin="${PREFIX}/bin/gamut"

	if [[ "${EUID}" -eq 0 ]]; then
		log_warn "当前以 root 身份运行，跳过桌面用户态自动应用；请切换回普通桌面用户执行:"
		log_warn "  ${bin} --deploy && ${bin} --auto-icons --apply-icons && ${bin} --launch-bar"
		return 0
	fi

	deploy_bundled_assets

	log_info "正在部署 Waybar / Niri / Mako / Kitty 配置、默认壁纸与圆形图标..."
	run_cmd "${bin}" --deploy
	ensure_niri_autostart "${bin}"
	run_cmd "${bin}" --auto-icons --apply-icons || true

	if [[ -z "${WAYLAND_DISPLAY:-}" && -z "${NIRI_SOCKET:-}" ]]; then
		log_warn "当前处于非图形终端（无 WAYLAND_DISPLAY），已完成配置部署；进入 Wayland 会话后将自动生效。"
		return 0
	fi

	log_info "正在平滑重启壳层守护、顶栏与桌面壁纸使整机配置立即生效..."
	if [[ "${DRY_RUN}" -eq 1 ]]; then
		printf '  [DRY-RUN] pkill -TERM -x gamut || true\n'
		printf '  [DRY-RUN] systemd-run --user --collect -p KillMode=process %s --shell-daemon\n' "${bin}"
		printf '  [DRY-RUN] %s --launch-bar\n' "${bin}"
		printf '  [DRY-RUN] pgrep -u %s -x swaybg || %s --apply-wallpaper\n' "${UID}" "${bin}"
		printf '  [DRY-RUN] pkill -USR1 -u %s -x kitty || true\n' "${UID}"
		return 0
	fi

	pkill -TERM -u "${UID}" -x gamut >/dev/null 2>&1 || true
	sleep 0.4
	if command -v systemd-run >/dev/null 2>&1; then
		systemd-run --user --collect -p KillMode=process \
			--setenv=WAYLAND_DISPLAY="${WAYLAND_DISPLAY:-}" \
			--setenv=NIRI_SOCKET="${NIRI_SOCKET:-}" \
			--setenv=XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-}" \
			--setenv=DISPLAY="${DISPLAY:-}" \
			"${bin}" --shell-daemon >/dev/null 2>&1 || \
			setsid -f "${bin}" --shell-daemon >/dev/null 2>&1 </dev/null
	else
		setsid -f "${bin}" --shell-daemon >/dev/null 2>&1 </dev/null
	fi
	sleep 0.8
	"${bin}" --launch-bar >/dev/null 2>&1 || "${bin}" --apply >/dev/null 2>&1 || true
	if ! pgrep -u "${UID}" -x swaybg >/dev/null 2>&1; then
		"${bin}" --apply-wallpaper >/dev/null 2>&1 || true
	fi
	pkill -USR1 -u "${UID}" -x kitty >/dev/null 2>&1 || true
	log_ok "Material Shell 已全部部署并立即生效！"
}

main() {
	parse_args "$@"

	if [[ ! -f "${PROJECT_DIR}/Makefile" ]]; then
		log_err "未在 ${PROJECT_DIR} 找到 Makefile，请在项目根目录或 scripts/ 下运行。"
		exit 1
	fi

	if [[ -n "${PKG_MGR}" ]]; then
		local norm
		norm="$(normalize_pkg_mgr "${PKG_MGR}")"
		if [[ -z "${norm}" ]]; then
			log_err "不支持的包管理器参数: ${PKG_MGR}"
			exit 2
		fi
		PKG_MGR="${norm}"
		log_info "已按命令行参数指定包管理器: ${PKG_MGR}"
	elif [[ "${SKIP_DEPS}" -eq 0 ]]; then
		if detect_distro_auto; then
			log_ok "自动识别发行版成功: ${DISTRO_NAME}（包管理器: ${PKG_MGR}）"
		else
			prompt_pkg_mgr_fallback
		fi
	fi

	if [[ "${SKIP_DEPS}" -eq 0 ]]; then
		install_dependencies
		ensure_material_icons_font
	else
		log_info "已按 --skip-deps 跳过系统依赖安装。"
	fi

	build_and_install

	if [[ "${SETUP_SUDO}" -eq 1 && -x "${SCRIPT_DIR}/setup-pkg-sudo.sh" ]]; then
		log_info "正在配置软件中心免密包管理权限..."
		run_cmd "${SCRIPT_DIR}/setup-pkg-sudo.sh"
	fi

	if [[ "${NO_APPLY}" -eq 0 ]]; then
		apply_shell_now
	else
		log_info "已按 --no-apply 跳过立即应用步骤。"
	fi

	log_ok "全部流程完成！运行 '${PREFIX}/bin/gamut' 可随时打开设置中心。"
	if [[ "${SETUP_SUDO}" -eq 0 ]]; then
		log_info "可选：如需软件中心免密安装/更新/卸载软件包，请运行 ./scripts/setup-pkg-sudo.sh"
	fi
}

main "$@"
