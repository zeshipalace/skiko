# 发布与恢复

命令从 Skiko 根目录运行。Mac 使用原生 ARM64 Python 3.10+ 和 JDK 21。Windows 可将 `python3` 换成可用的 Python。发布凭据仅用环境变量 `GITHUB_ACTOR` 与 `GITHUB_TOKEN` 或用户级 Gradle 属性 `gpr.user`、`gpr.key`，不要输出凭据。确认具备所需的 Packages 读写权限。云端调度另需已授权的 GitHub CLI。

## 发布前

- 对照 `git status --short --branch`、`git diff`、`git diff --cached`、`git log` 和 `git ls-remote origin refs/heads/voxzen` 审核变更。上游版本变动时先核对 [CMP 兼容性](../../../../VOXZEN.md)。私有 JNI 改动也要求核心 JAR 和 runtime 配套。涉及渲染时保留本机已验证的构建和测试结论。
- 用 `python3 -B ci/voxzen_release.py versions` 读取 GitHub Packages 的 AWT 版本索引，结合发布记录确认已用版本。用 `python3 -B ci/voxzen_release.py status "$version"` 逐模块查验目标。用过的序号只能恢复同次发布。只有明确要求升版或选定新版本后才修改 `deploy.version`。对照远端版本审核源码、资源、构建配置和文档，避免把开发机未提交的改动默认为发布内容。
- `build` 使用干净的本地提交快照。`local` 与 `ci` 要求本地和远端 `voxzen` 指向同一提交。只有版本和路线明确、对应操作已获授权才执行发布。只检查时不要调用上传或调度命令。

## Mac 本地构建上传

先按 [Mac 工具链](../../../../VOXZEN.md#mac-本地构建上传) 准备工具，运行 `python3 -B ci/voxzen_release.py doctor`。不调用 GitHub Actions。不要自动接受 SDK 协议、购买额度或切换至云端。

| 目的 | 命令 |
| --- | --- |
| 仅生成候选包 | `python3 -B ci/voxzen_release.py build "$version"` |
| 新构建并上传 | `python3 -B ci/voxzen_release.py local "$version"` |
| 上传已经构建的候选包、恢复同一次上传 | `python3 -B ci/voxzen_release.py local "$version" --resume` |
| 只读核验原候选与远端的所有文件 | `python3 -B ci/voxzen_release.py verify "$version" --candidate "$commit"` |

不要顺序执行前两条。构建产物在 `skiko/build/voxzen-releases/<版本>-<完整提交>/`。保留其中的清单和 Maven 仓库供恢复。先校验 iOS KLIB 原生归档、桌面二进制架构、资源校验值、POM 和 Gradle 元数据，再由独立 Gradle 工程上传。交叉编译和文件检查不能代替在 Windows、Linux 上实际加载 JNI。需要这些测试时另行在对应主机验证。

## GitHub Actions

```sh
python3 -B ci/voxzen_release.py ci "$version"
python3 -B ci/voxzen_release.py ci "$version" --resume
```

第一条仅调度。第二条按版本、范围和 SHA 定位原运行并等待、回读。等待 GitHub 收录运行记录，超时先查 `gh run list --repo zeshipalace/skiko --workflow publish-voxzen.yml --branch voxzen --commit "$commit"`，不能凭空列表判断调度失败。没有 gh 时，在已有授权下用 GitHub API 或手动界面传入 `ref=voxzen`、`version`、`expected_sha` 和 `scope`。不要暴露凭据。

- 默认 `all`，公共构件来自 Linux x64，Windows 单独发布无法升级全平台。只做 CI 验证时显式选 `--scope windows-dry-run`，只生成临时 Windows x64 构件。
- 完整验收使用 `python3 -B ci/voxzen_release.py verify "$version"`。核对四个公共模块、六个桌面 runtime、两个 Linux KLIB 和两个 iOS KLIB，包含 UIKit 互操作文件。只有回读通过后才能说已发布。单独发布平台只报告其范围。

## 中断恢复

先核对完整 SHA、原路线和远端各模块。先前已完整发布时只验收。遇到鉴权、网络或校验错误时停止写入。不要自行修改平台选择、版本或脚本来绕过冲突。

- Mac 中断后先用 `verify "$version" --candidate "$commit"` 核对原候选，`commit` 为完整提交号。若仅缺整组模块且获准继续上传，用 `local "$version" --resume` 复用原候选。已上传的模块必须逐文件匹配。发现同一模块缺件、摘要不符、候选内容变化，或已有上传但原候选丢失时停止，不用重新编译的产物拼接。
- 云端 `ci --resume` 只跟踪，不自动重新发布。原运行中未获得 Runner、且确认该作业没有写入时，可按用户授权只重跑该作业。若公共和非 Apple 构件都完整，仅两个 macOS runtime 和两个 iOS KLIB 全部缺失，可在同 SHA 上用 `ci "$version" --scope macos-recovery` 补发，再带同一范围执行 `--resume`。仅在对应整组缺失且需要该范围时使用 `windows` 或 `portable`。最后执行完整验收。
- 云端和本地构建不能相互冒充同一候选包。不可修复的半发布需明确新的版本决定，不覆盖、不删除、不挪用旧版本。
