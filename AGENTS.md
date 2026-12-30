# AGENTS.md

- Avoid unnecessary secondary labels and descriptions. Let the layout do the explaining.

## 涉密检查与屏蔽

- 读取、展示、暂存、提交、推送或编写文档前，先检查是否涉及本地涉密内容：
  `firmware/main/secrets.h`、`firmware/main/esp32_nas_rsa*`、`keys/`、`nas-hostkeys.txt`、
  `nas-info.md`、`setup/*.log`、`.env` 以及任何包含真实 IP/MAC、Wi-Fi、Web/MQTT 令牌、
  SSH 私钥或主机密钥的文件。
- 上述文件一律不加入 Git，不复制到 README、示例配置、提交信息、日志或回复中；
  需要说明时只引用路径和用途，不回显内容。
- 必须读取或执行可能输出敏感值的命令时，先做屏蔽：用 `<redacted>` 替换密码、令牌、私钥、
  主机密钥数组、真实 IP/MAC 等敏感值，只保留判断所需的最小信息。
- 提交前必须检查暂存区：`git status --short`、`git diff --cached --name-only`、
  `git diff --cached --check` 和 `git check-ignore`。若发现涉密内容已暂存或已提交，
  立即停止提交/推送，移除并提醒更换相关凭据。
- 示例配置只能使用占位值；构建产物、本地日志、个人笔记和密钥文件保持被 `.gitignore` 忽略。
