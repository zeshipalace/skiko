---
name: skiko-fork-release
description: 发布或恢复 zeshipalace/skiko 的 voxzen 分支，选择 Mac 本地构建上传或 GitHub Actions，检查已发布的 Maven 构件，按需升级 Voxzen，或单独做 Windows Maven Local 联调。支持后续只提交或只推送。
---

# Skiko 发布与 Voxzen 升级

从 `zeshipalace/skiko` 的 `voxzen` 分支根目录运行命令。根据用户选择的阶段工作。复用对话中明确的版本、路线、仓库和授权，询问方案、额度、进度时仅做只读检查。不要把“改发布流程”理解为发包。

| 用户意图 | 执行范围 |
| --- | --- |
| 查看当前状态 | `python3 -B ci/voxzen_release.py plan` 检查本地。`status "$version"` 检查远端，缺失和冲突分开报告 |
| 本机调试 | 走下方 Windows Maven Local 验证。版本保持不变，不修改远端 |
| 在 Mac 本地构建 | 只执行 [Mac 候选构建](references/publish.md#mac-本地构建上传)，不上传 |
| 发布、补发或恢复 | 先选择精确版本和发布路线，执行[发布与恢复](references/publish.md)。只要求发布时，远端回读验证通过后结束 |
| 同步更新 Voxzen | 使用[客户端升级](references/client.md)。可以单独执行，或在发布验收通过后执行。默认保留工作区改动 |
| 后续提交或推送 | 重新核对指定仓库的当前差异和远端。按[提交与推送](references/client.md#提交与推送)处理，不重复构建上传 |

GitHub Packages

1. 先运行 `plan`。比对本地与远端 `voxzen`、上次完整发布、两个仓库当前依赖和工作区。保留上游版本前缀，展示尚未占用的新序号建议。不要直接采用最新版本或自动递增。用户已指定版本，或明确要求递增时按其选择执行。
2. 缺少路线时提供 **Mac 本地构建上传** 和 **GitHub Actions 全平台发布**。本地方式用 Xcode、Docker 和 LLVM 交叉工具链，无需 Actions。云端方式由各平台 Runner 构建。已有选择时不重复确认，也不自行切换路线、调整预算或改 CI。用户说“Mac 本地构建上传并同步 Voxzen”时，先走 `local`，验收后再 `sync`。
3. 明确将要发布的版本、提交和用户指定的后续阶段。发布使用已经推送的 Skiko 提交。版本准备只涉及 `skiko/gradle.properties` 的 `deploy.version` 及本次相关文档。提交推送改动前确认已有对应授权，工作区里的其他修复不自动纳入。这里使用 Maven 版本与提交 SHA，不创建 Nebula 风格的标签或 GitHub Release。
4. 报告来源 SHA、版本、路线、候选目录或运行链接、实际验收结果和未测平台。命令启动、编译成功、上传成功和远端验收是不同状态。部分发布或冲突时先查现状，禁止覆盖同版本、盲目重发或自动升级客户端。

Windows Maven Local 验证

按 [VOXZEN.md](../../../VOXZEN.md#本地迭代开发机) 准备本机工具链。在 Skiko 执行 `.\gradlew.bat -p skiko :publishToMavenLocal '-Pdeploy.release=true'`。Voxzen 按 `.run/debugSteam.run.xml` 启动，临时附加 `-Pvoxzen.skiko.mavenLocal=true`。核对核心 JAR、宿主 runtime 和加载的 DLL，分别报告构建、窗口响应与用户要求的交互结果。不要提交本地优先配置。
