#!/usr/bin/env bash
# 在 NAS 上以 root 运行，创建一个只能执行关机命令的 SSH 账号。
#
# 用法：
#   sudo bash nas-setup-espctl.sh /path/to/esp32_nas_rsa.pub
#   sudo bash nas-setup-espctl.sh /path/to/esp32_nas_rsa.pub --test
#
# --test 时公钥登录只执行 echo ssh-ok，便于先验证连通性；
# 去掉 --test 再运行一次即切换为真正的关机命令。
set -euo pipefail

USER_NAME="${NAS_USER:-espctl}"
TEST_MODE=0
PUBKEY_FILE=""

for arg in "$@"; do
    case "$arg" in
        --test) TEST_MODE=1 ;;
        -h|--help) sed -n '1,14p' "$0"; exit 0 ;;
        -*) echo "未知参数: $arg" >&2; exit 1 ;;
        *)
            if [[ -n "$PUBKEY_FILE" ]]; then
                echo "只能指定一个公钥文件" >&2
                exit 1
            fi
            PUBKEY_FILE="$arg"
            ;;
    esac
done

if [[ -z "$PUBKEY_FILE" || ! -f "$PUBKEY_FILE" ]]; then
    echo "用法: sudo bash $0 <公钥文件> [--test]" >&2
    exit 1
fi

PUBKEY="$(tr -d '\r\n' < "$PUBKEY_FILE")"
if [[ "$PUBKEY" != ssh-* ]]; then
    echo "公钥文件格式不正确（需要 OpenSSH 公钥，例如 ssh-rsa AAAA...）" >&2
    exit 1
fi

if [[ "${EUID:-$(id -u)}" -ne 0 ]]; then
    echo "请以 root 运行：sudo bash $0 <公钥文件> [--test]" >&2
    exit 1
fi

if ! id "$USER_NAME" >/dev/null 2>&1; then
    useradd -m -s /bin/bash "$USER_NAME"
    echo "已创建用户 $USER_NAME"
else
    echo "用户 $USER_NAME 已存在，跳过创建"
fi

# 锁定密码，不允许密码登录，只允许公钥
passwd -l "$USER_NAME" >/dev/null 2>&1 || true

POWEROFF="$(command -v poweroff || true)"
if [[ -z "$POWEROFF" ]]; then
    echo "找不到 poweroff 命令" >&2
    exit 1
fi
echo "关机命令: $POWEROFF"

if [[ "$TEST_MODE" -eq 1 ]]; then
    FORCE_COMMAND="/bin/echo ssh-ok"
    echo "测试模式：登录后只会输出 ssh-ok，不会关机"
else
    FORCE_COMMAND="sudo -n $POWEROFF"
    echo "正式模式：登录成功后 NAS 会执行软关机"
fi

install -d -m 700 -o "$USER_NAME" -g "$USER_NAME" "/home/$USER_NAME/.ssh"
chmod go-w "/home/$USER_NAME"

AUTH_KEYS="/home/$USER_NAME/.ssh/authorized_keys"
TMP_KEYS="$(mktemp)"
if [[ -f "$AUTH_KEYS" ]]; then
    grep -vF "$PUBKEY" "$AUTH_KEYS" > "$TMP_KEYS" || true
fi
printf 'restrict,command="%s" %s\n' "$FORCE_COMMAND" "$PUBKEY" >> "$TMP_KEYS"
install -m 600 -o "$USER_NAME" -g "$USER_NAME" "$TMP_KEYS" "$AUTH_KEYS"
rm -f "$TMP_KEYS"
echo "已写入 $AUTH_KEYS"

SUDOERS="/etc/sudoers.d/espctl-poweroff"
printf '%s ALL=(root) NOPASSWD: %s\n' "$USER_NAME" "$POWEROFF" > "$SUDOERS"
chmod 440 "$SUDOERS"
visudo -cf "$SUDOERS"

echo "--- sshd 相关配置 ---"
sshd -T 2>/dev/null | grep -Ei '^(pubkeyauthentication|authorizedkeysfile|strictmodes|permitrootlogin|passwordauthentication)' || true

echo "--- 主机公钥指纹 ---"
for f in /etc/ssh/ssh_host_ed25519_key.pub /etc/ssh/ssh_host_ecdsa_key.pub /etc/ssh/ssh_host_rsa_key.pub; do
    [[ -f "$f" ]] && ssh-keygen -lf "$f"
done

echo "完成。"
