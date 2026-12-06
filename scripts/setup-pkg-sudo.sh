#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Kuimuztion
#
# setup-pkg-sudo.sh - 为当前用户配置 Material Shell 软件中心免密包管理权限
#
# 说明：
#   - 自动检测当前发行版原生包管理器绝对路径（dnf5/dnf/pacman/apt-get/
#     zypper/emerge/apk/xbps-install/xbps-remove），仅授予这些包管理命令的
#     最小范围 NOPASSWD sudo 权限，绝不放开全系统无密码 sudo。
#   - 写入前自动经 visudo -cf 语法校验，确保不会破坏系统 sudoers 配置。
#   - 支持 `--remove` 一键撤销并删除该规则文件。

set -euo pipefail

RULE_FILE="/etc/sudoers.d/material-shell-pkg"
TARGET_USER="${SUDO_USER:-$USER}"

usage() {
	cat <<'EOF'
用法:
  ./scripts/setup-pkg-sudo.sh           为当前用户启用软件中心免密包管理权限
  ./scripts/setup-pkg-sudo.sh --remove  撤销并删除免密包管理权限规则
EOF
}

if [[ "${1:-}" == "-h" || "${1:-}" == "--help" ]]; then
	usage
	exit 0
fi

if [[ "${1:-}" == "--remove" ]]; then
	echo "[Material Shell] 正在移除免密规则: ${RULE_FILE}"
	sudo rm -f "${RULE_FILE}"
	echo "[Material Shell] 已撤销免密包管理权限。"
	exit 0
fi

if [[ -z "${TARGET_USER}" || "${TARGET_USER}" == "root" ]]; then
	echo "错误: 请使用普通桌面用户运行本脚本（脚本内会按需调用 sudo）。" >&2
	exit 1
fi

CMDS=()
add_bin() {
	local p
	if p="$(command -v "$1" 2>/dev/null)" && [[ -x "${p}" ]]; then
		p="$(readlink -f "${p}" 2>/dev/null || echo "${p}")"
		CMDS+=("${p}")
	fi
}

if command -v dnf5 >/dev/null 2>&1; then
	add_bin dnf5
elif command -v dnf >/dev/null 2>&1; then
	add_bin dnf
elif command -v pacman >/dev/null 2>&1; then
	add_bin pacman
elif command -v apt-get >/dev/null 2>&1; then
	add_bin apt-get
elif command -v zypper >/dev/null 2>&1; then
	add_bin zypper
elif command -v emerge >/dev/null 2>&1; then
	add_bin emerge
elif command -v apk >/dev/null 2>&1; then
	add_bin apk
elif command -v xbps-install >/dev/null 2>&1; then
	add_bin xbps-install
	add_bin xbps-remove
fi

if [[ "${#CMDS[@]}" -eq 0 ]]; then
	echo "错误: 未检测到受支持的系统包管理器。" >&2
	exit 1
fi

# 拼接为逗号分隔的最小权限命令列表
CMD_LIST="$(IFS=', '; echo "${CMDS[*]}")"
TMP_FILE="$(mktemp /tmp/ms-sudoers-XXXXXX)"
trap 'rm -f "${TMP_FILE}"' EXIT

cat >"${TMP_FILE}" <<EOF
# Managed by Material Shell (scripts/setup-pkg-sudo.sh)
# 仅授予用户 ${TARGET_USER} 对系统包管理器的免密执行权限
${TARGET_USER} ALL=(root) NOPASSWD: ${CMD_LIST}
EOF

echo "[Material Shell] 检测到包管理器: ${CMD_LIST}"
echo "[Material Shell] 即将为用户 '${TARGET_USER}' 写入 ${RULE_FILE}（需输入一次当前密码）..."

sudo visudo -cf "${TMP_FILE}"
sudo install -m 0440 -o root -g root "${TMP_FILE}" "${RULE_FILE}"

echo "[Material Shell] 配置成功！软件与控制中心 (Win+H) 现在可直接免密安装/更新/卸载软件包。"
echo "[Material Shell] 如需撤销，随时运行: $0 --remove"
