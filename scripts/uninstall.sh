#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Kuimuztion
#
# uninstall.sh - Material Shell (gamut) 仅卸载用户配置与桌面状态脚本（保留全部已装依赖）
#
# 设计原则：
#   - 绝不卸载任何系统软件包或编译/运行依赖（pacman/dnf/apt/emerge 等均不触碰）。
#   - 仅停止 Material Shell 相关桌面服务（gamut/waybar/swaybg/mako），绝不波及 VMware 等用户应用。
#   - 无损还原 .pre-gamut.bak 备份与已覆写的 .desktop 图标，仅清理 GAMUT 生成的配置与缓存，
#     让桌面立即恢复至安装前的初始状态，便于前后对比演示或重新部署。

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"

APP_ID="io.github.kuimuztion.material-shell"
PREFIX="/usr/local"
DRY_RUN=0
AUTO_YES=0
KEEP_WALLPAPER=0
REMOVE_BIN=0
NO_STOP=0

usage() {
	cat <<'EOF'
Material Shell (gamut) 配置卸载脚本（保留全部已安装依赖，仅恢复桌面初始配置）

用法:
  ./scripts/uninstall.sh [选项]

选项:
  -y, --yes         跳过确认提示直接执行
  --dry-run         仅模拟打印将清理与还原的文件，不做任何实际修改
  --keep-wallpaper  保留默认静态壁纸 ~/Pictures/Wallpapers/default.png
  --no-stop         仅清理/还原配置文件，不停止当前运行的顶栏/壁纸/通知服务
  --remove-bin      除配置文件外，顺带卸载已安装的 gamut 二进制与共享资源（仍不卸载任何依赖）
  --prefix <路径>   配合 --remove-bin 指定安装前缀（默认: /usr/local）
  -h, --help        显示本帮助信息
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
		-y|--yes)
			AUTO_YES=1
			shift
			;;
		--dry-run)
			DRY_RUN=1
			shift
			;;
		--keep-wallpaper)
			KEEP_WALLPAPER=1
			shift
			;;
		--no-stop)
			NO_STOP=1
			shift
			;;
		--remove-bin)
			REMOVE_BIN=1
			shift
			;;
		--prefix)
			PREFIX="${2:?--prefix 需要目录参数}"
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

rm_path() {
	local target="$1"

	if [[ ! -e "${target}" && ! -L "${target}" ]]; then
		return 0
	fi
	if [[ -d "${target}" && ! -L "${target}" ]]; then
		run_cmd rm -rf -- "${target}"
	else
		run_cmd rm -f -- "${target}"
	fi
}

rmdir_if_empty() {
	local dir="$1"

	[[ -d "${dir}" ]] || return 0
	if [[ "${DRY_RUN}" -eq 1 ]]; then
		printf '  [DRY-RUN] rmdir --ignore-fail-on-non-empty %s\n' "${dir}"
		return 0
	fi
	rmdir --ignore-fail-on-non-empty -- "${dir}" 2>/dev/null || true
}

find_gamut_bin() {
	local cand=""

	for cand in "${PREFIX}/bin/gamut" "${HOME}/.local/bin/gamut" \
		    "${PROJECT_DIR}/gamut"; do
		if [[ -x "${cand}" ]]; then
			echo "${cand}"
			return 0
		fi
	done
	if command -v gamut >/dev/null 2>&1; then
		command -v gamut
		return 0
	fi
	return 1
}

# 仅温和终止 GAMUT 自身壳层及托管的顶栏/壁纸/通知守护，绝不触碰其他用户应用
stop_shell_services() {
	local uid_num="${UID:-$(id -u)}"
	local rt_dir="${XDG_RUNTIME_DIR:-/tmp}"
	local sock="${rt_dir}/material-shell-daemon.sock"
	local p=""

	if [[ "${NO_STOP}" -eq 1 ]]; then
		log_info "已按 --no-stop 跳过停止运行中服务。"
		return 0
	fi
	if [[ -z "${WAYLAND_DISPLAY:-}" && -z "${NIRI_SOCKET:-}" ]]; then
		log_info "当前无活动 Wayland 会话，跳过停止桌面服务。"
		return 0
	fi

	log_info "正在停止 Material Shell 壳层守护、顶栏与托管壁纸/通知服务..."
	if [[ "${DRY_RUN}" -eq 1 ]]; then
		printf '  [DRY-RUN] pkill -TERM -u %s -x gamut material-shell waybar mako\n' "${uid_num}"
		if [[ "${KEEP_WALLPAPER}" -eq 0 ]]; then
			printf '  [DRY-RUN] pkill -TERM -u %s -x swaybg\n' "${uid_num}"
		fi
		return 0
	fi

	# 若存在活跃 UNIX 套接字，优先发 quit 让 --shell-daemon 优雅释放资源并自行退出
	if [[ -S "${sock}" ]] && command -v python3 >/dev/null 2>&1; then
		python3 - "${sock}" >/dev/null 2>&1 <<'PY' || true
import socket, sys
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.settimeout(0.3)
try:
    s.connect(sys.argv[1])
    s.sendall(b"quit\n")
    s.recv(16)
finally:
    s.close()
PY
		sleep 0.25
	fi

	for p in gamut material-shell waybar mako; do
		pkill -TERM -u "${uid_num}" -x "${p}" >/dev/null 2>&1 || true
	done
	if [[ "${KEEP_WALLPAPER}" -eq 0 ]]; then
		pkill -TERM -u "${uid_num}" -x swaybg >/dev/null 2>&1 || true
	fi
	sleep 0.3
}

# 纯 Bash 兜底还原 icon-backups.ini 记录的原始 .desktop Icon= 字段
restore_desktop_icons_fallback() {
	local cfg_root="$1"
	local data_root="$2"
	local bk="${cfg_root}/material-shell/icon-backups.ini"
	local app_dir="${data_root}/applications"
	local in_orig=0
	local line=""
	local did=""
	local orig=""
	local dfile=""
	local tmp=""

	[[ -f "${bk}" ]] || return 0
	while IFS= read -r line || [[ -n "${line}" ]]; do
		line="${line%$'\r'}"
		if [[ "${line}" =~ ^\[.*\]$ ]]; then
			if [[ "${line}" == "[orig]" ]]; then
				in_orig=1
			else
				in_orig=0
			fi
			continue
		fi
		[[ "${in_orig}" -eq 1 ]] || continue
		[[ "${line}" == *=* ]] || continue
		did="${line%%=*}"
		orig="${line#*=}"
		dfile="${app_dir}/${did}"
		[[ -f "${dfile}" ]] || continue
		if [[ "${DRY_RUN}" -eq 1 ]]; then
			printf '  [DRY-RUN] restore Icon=%s in %s\n' "${orig}" "${dfile}"
			continue
		fi
		tmp="$(mktemp "${dfile}.restore.XXXXXX")"
		awk -v repl="Icon=${orig}" '
			BEGIN { done = 0 }
			!done && /^Icon=/ { print repl; done = 1; next }
			{ print }
		' "${dfile}" >"${tmp}" && mv -f "${tmp}" "${dfile}" || rm -f "${tmp}"
	done <"${bk}"
}

# 若备份文件已被手动删除但仍有 .desktop 指向 material-shell 图标目录，安全清掉指向失效路径的覆盖项
cleanup_orphan_desktop_icon_refs() {
	local data_root="$1"
	local app_dir="${data_root}/applications"
	local icon_dir="${data_root}/icons/material-shell"
	local dfile=""
	local base=""

	[[ -d "${app_dir}" ]] || return 0
	for dfile in "${app_dir}"/*.desktop; do
		[[ -f "${dfile}" ]] || continue
		if grep -q "^Icon=${icon_dir}/" "${dfile}" 2>/dev/null; then
			base="$(basename "${dfile}")"
			if [[ -f "/usr/share/applications/${base}" || \
			      -f "/usr/local/share/applications/${base}" ]]; then
				log_info "移除指向已清理图标目录的覆盖桌面项: ${dfile}"
				rm_path "${dfile}"
			else
				log_warn "发现自定义桌面项仍引用已卸载图标目录，请按需检查: ${dfile}"
			fi
		fi
	done
}

restore_and_clean_icons() {
	local cfg_root="$1"
	local data_root="$2"
	local bin=""

	log_info "正在还原已覆写的菜单图标并清理 Material Shell 生成图标..."
	if [[ -f "${cfg_root}/material-shell/icon-backups.ini" ]]; then
		if bin="$(find_gamut_bin)"; then
			run_cmd "${bin}" --restore-icons >/dev/null 2>&1 || true
		fi
		# 补全还原备份表中可能残留的条目（如二进制未运行或应用曾变更）
		restore_desktop_icons_fallback "${cfg_root}" "${data_root}"
	fi
	if [[ "${DRY_RUN}" -eq 0 ]]; then
		cleanup_orphan_desktop_icon_refs "${data_root}"
	fi

	rm_path "${data_root}/icons/material-shell"
	rm_path "${data_root}/icons/hicolor/scalable/apps/${APP_ID}.svg"
	rm_path "${data_root}/applications/${APP_ID}.desktop"

	if [[ "${DRY_RUN}" -eq 0 ]]; then
		if command -v update-desktop-database >/dev/null 2>&1 && \
		   [[ -d "${data_root}/applications" ]]; then
			update-desktop-database "${data_root}/applications" >/dev/null 2>&1 || true
		fi
		if command -v gtk-update-icon-cache >/dev/null 2>&1 && \
		   [[ -d "${data_root}/icons/hicolor" ]]; then
			gtk-update-icon-cache -q -t -f "${data_root}/icons/hicolor" >/dev/null 2>&1 || true
		fi
	fi
}

clean_waybar_config() {
	local cfg_root="$1"
	local wb_dir="${cfg_root}/waybar"
	local is_gamut=0
	local f=""

	[[ -d "${wb_dir}" ]] || return 0
	log_info "正在检查并清理 Waybar 的 Material Shell 配置..."

	if grep -q "Generated by material-shell" \
		"${wb_dir}/colors.css" "${wb_dir}/style.css" 2>/dev/null; then
		is_gamut=1
	fi

	for f in config.jsonc style.css colors.css google-logo.svg \
		 dock.jsonc dock.css; do
		if [[ -f "${wb_dir}/${f}.pre-gamut.bak" ]]; then
			run_cmd mv -f "${wb_dir}/${f}.pre-gamut.bak" "${wb_dir}/${f}"
		elif [[ "${is_gamut}" -eq 1 && -f "${wb_dir}/${f}" ]]; then
			rm_path "${wb_dir}/${f}"
		fi
	done
	rmdir_if_empty "${wb_dir}"
}

clean_niri_config() {
	local cfg_root="$1"
	local niri_dir="${cfg_root}/niri"
	local niri_cfg="${niri_dir}/config.kdl"
	local niri_ms="${niri_dir}/material-shell.kdl"
	local tmp=""

	[[ -d "${niri_dir}" ]] || return 0
	log_info "正在还原 Niri 配置并移除 material-shell.kdl..."

	rm_path "${niri_ms}"

	if [[ -f "${niri_cfg}.pre-gamut.bak" ]]; then
		log_info "检测到安装前备份，正在恢复原有 ${niri_cfg}..."
		run_cmd mv -f "${niri_cfg}.pre-gamut.bak" "${niri_cfg}"
	elif [[ -f "${niri_cfg}" ]]; then
		if head -n 2 "${niri_cfg}" 2>/dev/null | \
		   grep -q "Niri 26.04+ config generated by material-shell"; then
			log_info "移除 Material Shell 生成的默认 ${niri_cfg}（恢复 Niri 初始默认行为）..."
			rm_path "${niri_cfg}"
		elif grep -qE 'include "material-shell\.kdl"|Added by Material Shell \(gamut\) installer|--shell-daemon' \
		     "${niri_cfg}" 2>/dev/null; then
			log_info "正在从现有 ${niri_cfg} 中剥离 Material Shell 注入的自启与 include 行..."
			if [[ "${DRY_RUN}" -eq 1 ]]; then
				printf '  [DRY-RUN] strip GAMUT lines from %s\n' "${niri_cfg}"
			else
				tmp="$(mktemp "${niri_cfg}.uninstall.XXXXXX")"
				awk '
					/^\/\/ Added by Material Shell \(gamut\) installer$/ { in_blk = 1; next }
					in_blk && /^(spawn-at-startup "(waybar|swaybg|.*gamut)"|include "material-shell\.kdl")/ { next }
					in_blk && /^[[:space:]]*$/ { in_blk = 0; next }
					{ in_blk = 0 }
					/include "material-shell\.kdl"/ { next }
					/--shell-daemon/ { next }
					{ print }
				' "${niri_cfg}" >"${tmp}" && mv -f "${tmp}" "${niri_cfg}" || rm -f "${tmp}"
			fi
		fi
	fi
	rmdir_if_empty "${niri_dir}"
}

clean_mako_config() {
	local cfg_root="$1"
	local mako_dir="${cfg_root}/mako"
	local mako_cfg="${mako_dir}/config"

	[[ -d "${mako_dir}" ]] || return 0
	if [[ -f "${mako_cfg}.pre-gamut.bak" ]]; then
		log_info "正在恢复安装前备份的 ${mako_cfg}..."
		run_cmd mv -f "${mako_cfg}.pre-gamut.bak" "${mako_cfg}"
	elif [[ -f "${mako_cfg}" ]] && \
	     grep -q "Generated by material-shell" "${mako_cfg}" 2>/dev/null; then
		log_info "正在清理 Material Shell 生成的 Mako 通知配置..."
		rm_path "${mako_cfg}"
	fi
	rmdir_if_empty "${mako_dir}"
}

file_matches_any_ref() {
	local target="$1"
	shift
	local ref=""

	[[ -f "${target}" ]] || return 1
	for ref in "$@"; do
		if [[ -f "${ref}" ]] && cmp -s "${target}" "${ref}"; then
			return 0
		fi
	done
	return 1
}

clean_kitty_config() {
	local cfg_root="$1"
	local kitty_dir="${cfg_root}/kitty"
	local kconf="${kitty_dir}/kitty.conf"
	local ktheme="${kitty_dir}/theme.conf"
	local remove_theme=0

	[[ -d "${kitty_dir}" ]] || return 0
	log_info "正在检查并还原 Kitty 终端配置..."

	if [[ -f "${kconf}.pre-gamut.bak" ]]; then
		run_cmd mv -f "${kconf}.pre-gamut.bak" "${kconf}"
		remove_theme=1
	elif [[ -f "${kconf}" ]] && \
	     ( file_matches_any_ref "${kconf}" \
		"${PROJECT_DIR}/data/kitty/kitty.conf" \
		"${PREFIX}/share/gamut/kitty/kitty.conf" \
		"/usr/local/share/gamut/kitty/kitty.conf" \
		"/usr/share/gamut/kitty/kitty.conf" || \
	       grep -q "Kitty Terminal Configuration (Niri + GAMUT / Material Shell)" \
		"${kconf}" 2>/dev/null ); then
		rm_path "${kconf}"
		remove_theme=1
	fi

	if [[ "${remove_theme}" -eq 1 && -f "${ktheme}" ]]; then
		if file_matches_any_ref "${ktheme}" \
			"${PROJECT_DIR}/data/kitty/theme.conf" \
			"${PREFIX}/share/gamut/kitty/theme.conf" \
			"/usr/local/share/gamut/kitty/theme.conf" \
			"/usr/share/gamut/kitty/theme.conf" || \
		   grep -q "Catppuccin Mocha Color Scheme for Kitty" "${ktheme}" 2>/dev/null; then
			rm_path "${ktheme}"
		fi
	fi
	rmdir_if_empty "${kitty_dir}"
}

clean_gtk_theme_sync() {
	local cfg_root="$1"
	local sub=""
	local gdir=""
	local css=""
	local ini=""
	local tmp=""
	local rem=""

	log_info "正在清理 GTK3/GTK4 Material 主题同步文件..."
	for sub in gtk-3.0 gtk-4.0; do
		gdir="${cfg_root}/${sub}"
		css="${gdir}/colors.css"
		ini="${gdir}/settings.ini"

		if [[ -f "${css}" ]] && \
		   grep -q "Generated by material-shell global theme sync" "${css}" 2>/dev/null; then
			rm_path "${css}"
		fi

		if [[ -f "${ini}" ]] && \
		   grep -q "^gtk-application-prefer-dark-theme=" "${ini}" 2>/dev/null; then
			if [[ "${DRY_RUN}" -eq 1 ]]; then
				printf '  [DRY-RUN] remove gtk-application-prefer-dark-theme from %s\n' "${ini}"
			else
				tmp="$(mktemp "${ini}.uninstall.XXXXXX")"
				grep -v '^gtk-application-prefer-dark-theme=' "${ini}" >"${tmp}" || true
				# 若去除该键后仅剩空 [Settings] 节头则直接删除，恢复默认 GTK 外观
				rem="$(awk '!/^[[:space:]]*$/ && !/^[[:space:]]*\[Settings\][[:space:]]*$/ { c++ } END { print c+0 }' "${tmp}")"
				if [[ "${rem}" -eq 0 ]]; then
					rm -f "${tmp}" "${ini}"
				else
					mv -f "${tmp}" "${ini}"
				fi
			fi
		fi
		rmdir_if_empty "${gdir}"
	done

	if command -v gsettings >/dev/null 2>&1; then
		if [[ "${DRY_RUN}" -eq 1 ]]; then
			printf '  [DRY-RUN] gsettings set org.gnome.desktop.interface color-scheme default\n'
		else
			gsettings set org.gnome.desktop.interface color-scheme default >/dev/null 2>&1 || true
		fi
	fi
}

clean_bundled_wallpaper() {
	local wall_dir="${HOME}/Pictures/Wallpapers"
	local dst_wall="${wall_dir}/default.png"

	if [[ "${KEEP_WALLPAPER}" -eq 1 ]]; then
		log_info "已按 --keep-wallpaper 保留默认壁纸。"
		return 0
	fi
	[[ -f "${dst_wall}" ]] || return 0

	if file_matches_any_ref "${dst_wall}" \
		"${PROJECT_DIR}/data/wallpapers/default.png" \
		"${PREFIX}/share/gamut/wallpapers/default.png" \
		"/usr/local/share/gamut/wallpapers/default.png" \
		"/usr/share/gamut/wallpapers/default.png"; then
		log_info "正在移除 Material Shell 部署的默认静态壁纸: ${dst_wall}"
		rm_path "${dst_wall}"
		rmdir_if_empty "${wall_dir}"
	else
		log_warn "检测到 ${dst_wall} 已被用户自定义替换，予以保留。"
	fi
}

clean_gamut_state_dirs() {
	local cfg_root="$1"
	local cache_root="$2"
	local rt_dir="${XDG_RUNTIME_DIR:-/tmp}"

	log_info "正在清理 Material Shell 配置、缓存与运行时目录..."
	rm_path "${cfg_root}/material-shell"
	rm_path "${cache_root}/material-shell"
	rm_path "${rt_dir}/material-shell"
	rm_path "${rt_dir}/material-shell-daemon.sock"
	rm_path "/tmp/material-shell-daemon-${UID:-$(id -u)}.sock"
}

maybe_remove_binary() {
	if [[ "${REMOVE_BIN}" -ne 1 ]]; then
		return 0
	fi
	if [[ ! -f "${PROJECT_DIR}/Makefile" ]]; then
		log_warn "未找到 ${PROJECT_DIR}/Makefile，跳过 --remove-bin。"
		return 0
	fi
	log_info "正在按 --remove-bin 卸载 ${PREFIX} 下的 gamut 二进制与共享资源（保留全部系统依赖）..."
	if [[ -w "${PREFIX}" || ( ! -e "${PREFIX}" && -w "$(dirname "${PREFIX}")" ) ]]; then
		run_cmd make -C "${PROJECT_DIR}" PREFIX="${PREFIX}" uninstall
	else
		run_root make -C "${PROJECT_DIR}" PREFIX="${PREFIX}" uninstall
	fi
}

refresh_desktop_session() {
	local uid_num="${UID:-$(id -u)}"

	if [[ -z "${WAYLAND_DISPLAY:-}" && -z "${NIRI_SOCKET:-}" ]]; then
		return 0
	fi
	log_info "正在刷新 Niri 与 Kitty 会话使初始外观立即生效..."
	if [[ -n "${NIRI_SOCKET:-}" ]] && command -v niri >/dev/null 2>&1; then
		run_cmd niri msg action load-config-file >/dev/null 2>&1 || true
	fi
	if [[ "${DRY_RUN}" -eq 1 ]]; then
		printf '  [DRY-RUN] pkill -USR1 -u %s -x kitty || true\n' "${uid_num}"
	else
		pkill -USR1 -u "${uid_num}" -x kitty >/dev/null 2>&1 || true
	fi
}

confirm_uninstall() {
	local ans=""

	if [[ "${DRY_RUN}" -eq 1 || "${AUTO_YES}" -eq 1 ]]; then
		return 0
	fi
	printf '\n'
	log_warn "即将卸载 Material Shell (gamut) 的用户配置文件并恢复桌面至初始状态："
	printf '  - 清理/还原: Waybar、Niri (material-shell.kdl / config.kdl)、Mako、Kitty、GTK3/4 主题同步\n'
	printf '  - 还原并清理: ~/.local/share/icons/material-shell 及菜单图标覆写、material-shell 配置与缓存\n'
	if [[ "${KEEP_WALLPAPER}" -eq 0 ]]; then
		printf '  - 移除随附默认壁纸: ~/Pictures/Wallpapers/default.png（仅当与内置版本完全一致时）\n'
	fi
	printf '  - 保留全部已安装的系统依赖包'
	if [[ "${REMOVE_BIN}" -eq 0 ]]; then
		printf '与 gamut 二进制（如需连同二进制移除请加 --remove-bin）\n'
	else
		printf '（按 --remove-bin 移除 %s 下的 gamut 二进制）\n' "${PREFIX}"
	fi
	printf '\n'
	if ! read -r -p "确认仅卸载以上配置并恢复初始桌面？[y/N] " ans; then
		log_warn "已取消卸载。"
		exit 0
	fi
	case "${ans,,}" in
	y|yes)
		return 0
		;;
	*)
		log_warn "已取消卸载。"
		exit 0
		;;
	esac
}

main() {
	local cfg_root="${XDG_CONFIG_HOME:-${HOME}/.config}"
	local cache_root="${XDG_CACHE_HOME:-${HOME}/.cache}"
	local data_root="${XDG_DATA_HOME:-${HOME}/.local/share}"

	parse_args "$@"
	confirm_uninstall

	stop_shell_services
	restore_and_clean_icons "${cfg_root}" "${data_root}"
	clean_waybar_config "${cfg_root}"
	clean_niri_config "${cfg_root}"
	clean_mako_config "${cfg_root}"
	clean_kitty_config "${cfg_root}"
	clean_gtk_theme_sync "${cfg_root}"
	clean_bundled_wallpaper
	clean_gamut_state_dirs "${cfg_root}" "${cache_root}"
	maybe_remove_binary
	refresh_desktop_session

	printf '\n'
	if [[ "${DRY_RUN}" -eq 1 ]]; then
		log_ok "Dry-Run 模拟完成（未对系统或配置文件做任何修改）。"
	else
		log_ok "Material Shell 配置已全部卸载并恢复初始外观（已安装依赖已完整保留）！"
		log_info "如需重新应用全部配置，运行: ./scripts/install.sh --skip-deps"
	fi
}

main "$@"
