#!/usr/bin/env bash
# 在 NAS 上以 root 运行，创建两个只能执行白名单命令的 SSH 账号：
#   espctl (NAS_USER)     仅允许关机
#   espfn  (NAS_FN_USER)  仅允许开启/关闭/查看 FN Connect 服务
#
# 用法：
#   sudo bash nas-setup-espctl.sh /path/to/esp32_nas_rsa.pub
#   sudo bash nas-setup-espctl.sh /path/to/esp32_nas_rsa.pub --test
#
# --test 时两个账号公钥登录都只执行 echo ssh-ok，便于先验证连通性；
# 去掉 --test 再运行一次即切换为真正的关机 / FN Connect 控制权限。
set -euo pipefail

USER_NAME="${NAS_USER:-espctl}"
FN_USER_NAME="${NAS_FN_USER:-espfn}"
TEST_MODE=0
PUBKEY_FILE=""

for arg in "$@"; do
    case "$arg" in
        --test) TEST_MODE=1 ;;
        -h|--help) sed -n '1,11p' "$0"; exit 0 ;;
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

POWEROFF="$(command -v poweroff || true)"
if [[ -z "$POWEROFF" ]]; then
    echo "找不到 poweroff 命令" >&2
    exit 1
fi
echo "关机命令: $POWEROFF"

ensure_user() {
    local user="$1"
    if ! id "$user" >/dev/null 2>&1; then
        useradd -m -s /bin/bash "$user"
        echo "已创建用户 $user"
    else
        echo "用户 $user 已存在，跳过创建"
    fi
    # 锁定密码，不允许密码登录，只允许公钥
    passwd -l "$user" >/dev/null 2>&1 || true
}

install_authorized_key() {
    local user="$1"
    local force_command="$2"
    local pubkey="$3"
    local auth="/home/$user/.ssh/authorized_keys"
    local tmp
    tmp="$(mktemp)"

    install -d -m 700 -o "$user" -g "$user" "/home/$user/.ssh"
    chmod go-w "/home/$user"

    if [[ -f "$auth" ]]; then
        grep -vF "$pubkey" "$auth" > "$tmp" || true
    fi
    printf 'restrict,command="%s" %s\n' "$force_command" "$pubkey" >> "$tmp"
    install -m 600 -o "$user" -g "$user" "$tmp" "$auth"
    rm -f "$tmp"
    echo "已写入 $auth"
}

ensure_user "$USER_NAME"
ensure_user "$FN_USER_NAME"

# ---------------------------------------------------------------------------
# FN Connect 受限帮助程序（只有 espfn 通过 sudo 白名单调用）
# ---------------------------------------------------------------------------
install -d -m 755 /usr/local/sbin

cat > /usr/local/sbin/espfn-dispatch <<'DISPATCH'
#!/usr/bin/env bash
# Runs as the unprivileged espfn user. Validates the SSH command, then asks
# sudo for the root helper with one fixed argv value (no shell expansion).
set -euo pipefail

action="${SSH_ORIGINAL_COMMAND:-fnconnect-status}"
case "$action" in
    fnconnect-on|fnconnect-off|fnconnect-status) ;;
    *)
        echo "espfn: command not allowed" >&2
        exit 126
        ;;
esac

exec sudo -n /usr/local/sbin/espfn-ctl "$action"
DISPATCH
chmod 755 /usr/local/sbin/espfn-dispatch
chown root:root /usr/local/sbin/espfn-dispatch

cat > /usr/local/sbin/espfn-ctl <<'ESPCTL'
#!/usr/bin/env bash
# Root helper for FN Connect control.
# The switch state lives in the local PostgreSQL database "trim_connect":
# table "system", key "trim_connect", value "open" or "closed".
# trim_connect.service stays running, so the helper changes the database value
# and restarts the service to make the relay pick up the new state.
# Reads an optional root-owned config at /etc/espfn-ctl.conf.
set -euo pipefail

FNCONNECT_UNIT=""
FNCONNECT_DB="trim_connect"
FNCONNECT_KEY="trim_connect"
CONFIG_FILE="/etc/espfn-ctl.conf"
if [[ -f "$CONFIG_FILE" ]]; then
    # shellcheck disable=SC1090
    source "$CONFIG_FILE"
fi

ACTION="${1:-fnconnect-status}"

if [[ "${EUID:-$(id -u)}" -ne 0 ]]; then
    echo "espfn-ctl must run as root" >&2
    exit 1
fi

case "$ACTION" in
    fnconnect-on|fnconnect-off|fnconnect-status) ;;
    *)
        echo "espfn-ctl: unsupported action: $ACTION" >&2
        exit 126
        ;;
esac

find_unit() {
    if [[ -n "${FNCONNECT_UNIT:-}" ]]; then
        printf '%s\n' "$FNCONNECT_UNIT"
        return 0
    fi

    local installed candidate
    installed="$(systemctl list-unit-files --no-legend --type=service 2>/dev/null | awk '{print $1}')" || true

    # 飞牛不同版本的 FN Connect 服务名不完全一致。
    for candidate in fn-connect.service trim_connect.service trim-connect.service fnconnect.service fn_connect.service; do
        if grep -Fxq "$candidate" <<< "$installed"; then
            printf '%s\n' "$candidate"
            return 0
        fi
    done

    candidate="$(grep -Ei '^(fn[-_]?connect|trim[-_]?connect).*\.service$' <<< "$installed" | head -n 1 || true)"
    if [[ -n "$candidate" ]]; then
        printf '%s\n' "$candidate"
        return 0
    fi
    return 1
}

UNIT="$(find_unit || true)"
if [[ -z "$UNIT" ]]; then
    echo "fnconnect: no FN Connect systemd service found; set FNCONNECT_UNIT in $CONFIG_FILE" >&2
    exit 1
fi

active_state() {
    systemctl is-active "$UNIT" 2>/dev/null || true
}

psql_as_postgres() {
    if command -v runuser >/dev/null 2>&1; then
        runuser -u postgres -- psql "$@"
    else
        sudo -u postgres psql "$@"
    fi
}

db_state() {
    psql_as_postgres -qAt -d "$FNCONNECT_DB" \
        -c "SELECT value FROM system WHERE key = '$FNCONNECT_KEY'" 2>/dev/null
}

set_db_state() {
    local value="$1" result
    result="$(psql_as_postgres -qAt -d "$FNCONNECT_DB" \
        -c "UPDATE system SET value = '$value', updated_time = (extract(epoch from now()) * 1000)::bigint WHERE key = '$FNCONNECT_KEY' RETURNING value" 2>/dev/null)" || return 1
    [[ "$result" == "$value" ]]
}

restart_unit() {
    if ! systemctl restart "$UNIT"; then
        return 1
    fi
    for _ in $(seq 1 12); do
        if [[ "$(active_state)" == "active" ]]; then
            return 0
        fi
        sleep 1
    done
    return 1
}

apply_state() {
    local target="$1" verb="$2" previous state
    previous="$(db_state || true)"
    if [[ -z "$previous" ]]; then
        echo "fnconnect-$verb failed: database $FNCONNECT_DB has no '$FNCONNECT_KEY' key" >&2
        return 1
    fi
    if ! set_db_state "$target"; then
        echo "fnconnect-$verb failed: could not update database state" >&2
        return 1
    fi
    if ! restart_unit; then
        echo "fnconnect-$verb failed: could not restart $UNIT" >&2
        if set_db_state "$previous" && restart_unit; then
            echo "fnconnect-$verb rolled back to state=$previous" >&2
        fi
        return 1
    fi
    state="$(db_state || true)"
    if [[ "$state" != "$target" ]]; then
        echo "fnconnect-$verb failed: state=${state:-empty} after restart" >&2
        return 1
    fi
    echo "fnconnect-$verb ok state=$state unit=$UNIT"
    return 0
}

case "$ACTION" in
    fnconnect-on)
        apply_state open on
        ;;
    fnconnect-off)
        apply_state closed off
        ;;
    fnconnect-status)
        state="$(db_state || true)"
        if [[ -z "$state" ]]; then
            echo "fnconnect-status failed: database $FNCONNECT_DB has no '$FNCONNECT_KEY' key" >&2
            exit 1
        fi
        enabled="$(systemctl is-enabled "$UNIT" 2>/dev/null || true)"
        echo "fnconnect-status state=$state unit=$UNIT active=$(active_state) enabled=$enabled"
        ;;
esac
ESPCTL
chmod 755 /usr/local/sbin/espfn-ctl
chown root:root /usr/local/sbin/espfn-ctl

if [[ ! -f /etc/espfn-ctl.conf ]]; then
    cat > /etc/espfn-ctl.conf <<'CONF'
# Optional: override the auto-detected FN Connect systemd unit.
# Leave empty to auto-detect (fn-connect, trim_connect, trim-connect, ...).
FNCONNECT_UNIT=
# Optional: override the database/key if fnOS changes its schema.
# FNCONNECT_DB=trim_connect
# FNCONNECT_KEY=trim_connect
CONF
    chown root:root /etc/espfn-ctl.conf
    chmod 600 /etc/espfn-ctl.conf
fi

SUDOERS_FN="/etc/sudoers.d/espfn-ctl"
cat > "$SUDOERS_FN" <<EOF
# Allow $FN_USER_NAME to run only the restricted FN Connect helper as root.
$FN_USER_NAME ALL=(root) NOPASSWD: /usr/local/sbin/espfn-ctl fnconnect-on, /usr/local/sbin/espfn-ctl fnconnect-off, /usr/local/sbin/espfn-ctl fnconnect-status
EOF
chmod 440 "$SUDOERS_FN"
visudo -cf "$SUDOERS_FN"

if [[ "$TEST_MODE" -eq 1 ]]; then
    POWEROFF_FORCE_COMMAND="/bin/echo ssh-ok"
    FN_FORCE_COMMAND="/bin/echo ssh-ok"
    echo "测试模式：两个账号登录后只会输出 ssh-ok，不会关机也不会操作 FN Connect"
else
    POWEROFF_FORCE_COMMAND="sudo -n $POWEROFF"
    FN_FORCE_COMMAND="/usr/local/sbin/espfn-dispatch"
    echo "正式模式：espctl 登录会执行软关机；espfn 登录只允许 FN Connect 开关/状态"
fi

install_authorized_key "$USER_NAME" "$POWEROFF_FORCE_COMMAND" "$PUBKEY"
install_authorized_key "$FN_USER_NAME" "$FN_FORCE_COMMAND" "$PUBKEY"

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
