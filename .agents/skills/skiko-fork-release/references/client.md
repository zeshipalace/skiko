# 从 GitHub Packages 更新 Voxzen

定位用户指定的 Voxzen 仓库，核实 `origin` 是 `zeshipalace/Voxzen`，先读该仓库的 `AGENTS.md`。检查当前分支、HEAD、暂存区、已有改动和未跟踪文件。允许使用维护分支，不自动切到默认分支。仅处理用户选定的精确版本。

从 Skiko 根目录执行，`client` 是 Voxzen 绝对路径。紧接 Mac 发布或恢复时用第一条并指定原候选的完整提交号。独立升级到已验收版本或从 CI 发布时用第二条。

```sh
python3 -B ci/voxzen_release.py sync "$version" --candidate "$commit" --voxzen "$client"
# 或
python3 -B ci/voxzen_release.py sync "$version" --voxzen "$client"
```

命令先从远端验收完整版本，再通过 Gradle 临时覆盖版本、关闭 Skiko Maven Local、比较宿主运行配置实际解析的核心和 runtime SHA-256。成功后仅更新根目录 `gradle.properties` 的 `voxzen.skiko.version`。已经一致时仍做验证。保留 SaltUI、其他仓库源和所有无关改动。若新版本需要额外的 API 迁移或平台行为变更，按用户指定范围独立处理。

用常规远端设置复核依赖并执行用户指定的构建和交互验收。Windows 的 `debugSteam` 以当前仓库 `.run` 为准，不带本地 Skiko 开关。在 Mac 上报告实际验证的平台，不把 Mac 验收当作 Windows 右键菜单的性能结论。若只要求升级，在工作区结束，不暂存或推送。

## 提交与推送

- 发布 Skiko、同步 Voxzen 和 Git 操作可以独立请求。列出已获授权的仓库与动作。只提交就不推送，只推送已有提交就不新建提交。后续请求先复查变化，避免重复发布。
- 每仓库重新核对 `git remote get-url --push --all origin`、当前分支与上游、完整 HEAD、工作区与暂存差异。按目标文件和行单独准备提交，保护混合改动和已有暂存。核对候选差异、二进制摘要、`git diff --cached --check` 及 `git write-tree`。提交后核对父节点与树，遵守仓库钩子。不要顺带提交调试参数、缓存、凭据或临时产物。
- 推送前对比远端基线与将发送的所有提交。发现其他提交、分叉、分支变动或授权不明确时先停下核对。仅快进指定分支，不重写历史。连接中断先回读远端，不重复推送。分仓库报告版本、变动、验证、提交号和远端回读结果。
