# 风暴之眼 Desktop

Windows/macOS 桌面服务控制器。它启动一个 `codebase-memory-mcp console` 子进程，为图谱控制台和本机 MCP 客户端提供服务。

## 功能

- 独立窗口和系统托盘。
- 启动、停止、重启 Desktop 自己管理的 MCP 可视化服务。
- 展示状态、PID、端口、运行时间、内存、实时日志和 MCP 调用统计。
- 在独立 Electron 窗口中打开图谱控制台。
- 桌面端重启后通过本地身份标记接管同一个服务 PID。
- 外部启动且不属于 Desktop 管理的服务仅展示状态，不提供停止操作。
- Windows 支持校验和验证后的 Setup 自动升级；macOS 暂不支持应用内自动升级。
- 提供“AI 接入”区域，可复制给 Agent 使用的本机 MCP 操作提示词。

## 本地运行

```powershell
cd desktop
npm install
npm start
```

开发模式按顺序查找服务二进制：

1. `CBM_BINARY`
2. Electron `resources/bin`
3. `%LOCALAPPDATA%\Programs\codebase-memory-mcp`（Windows）
4. 仓库的 `build/c/codebase-memory-mcp`（Windows 带 `.exe`）

端口读取 `~/.cache/codebase-memory-mcp/config.json` 的 `ui_port`，无有效配置时使用 `9749`。健康检查只访问 `http://127.0.0.1:<port>/api/processes`。

## 多个 Agent 共用一个服务

在桌面窗口启动服务后，Codex 和 Claude Code 已有的默认本机 MCP 配置会自动切换到同一端口的 `/mcp`。已打开的客户端需要重新连接或重启才能读取新配置。旧 stdio 进程随原会话退出。首次接入可在图谱控制台的集成页面应用配置。已有的自定义启动参数、远程地址和 Codex 的逐工具审批设置会保留。

支持 Streamable HTTP 的其他客户端也可以使用 `http://127.0.0.1:<端口>/mcp`，并设置请求头 `Authorization: Bearer <凭据>`。凭据位于 Electron 用户数据目录的 `desktop-mcp.token`，也可以从本机已迁移的 Codex 配置读取。每个客户端有独立的 MCP 会话，共用桌面进程和项目监听器。索引期间可能短暂出现索引工作进程。

使用这个地址时，桌面服务需要保持运行。如需恢复独立 stdio 模式，可以停止桌面服务，然后运行独立 CLI 的 `install -y` 并重启客户端。

### Windows 任务管理器里有多个同名进程

在“详细信息”中打开“命令行”和“PID”列，或用下面的只读命令按角色查看进程。命令只输出角色和进程号，避免打印索引参数中的仓库路径。

```powershell
Get-CimInstance Win32_Process -Filter "Name='codebase-memory-mcp.exe'" |
    Select-Object ProcessId, ParentProcessId, @{Name='Role'; Expression={
        if ($_.CommandLine -match '--index-worker') { 'index worker' }
        elseif ($_.CommandLine -match '\bconsole\b') { 'desktop console' }
        elseif ($_.CommandLine -match '\bserve\b') { 'HTTP server' }
        else { 'stdio or CLI' }
    }}
```

- 桌面窗口的 PID 应与 `desktop console` 一致。Codex 使用 `/mcp` 时，每个会话独立握手，共用这个后端。
- 索引和监听刷新会短暂启动 `index worker`。日志里的 `index.supervisor.spawn` 会记录工作进程 PID，结束时有 `index.supervisor.reap`。Windows 会在主管进程退出时回收它启动的索引进程树。
- 如果空闲时仍有多个由 Codex 直接启动的 stdio 进程，请检查生效的 `[mcp_servers.codebase-memory-mcp]` 是否仍用 `command`。迁移到桌面服务后，旧会话需要重连。自定义启动参数会保留，独立 stdio 连接各有自己的进程。

## 测试与检查

```powershell
npm test
npm run check
```

## 构建安装包

先确保对应架构的 UI 二进制存在。Windows 默认从 `../build/c/codebase-memory-mcp.exe` 查找：

```powershell
npm run dist:win
```

macOS 将二进制放入 `desktop/resources/bin/codebase-memory-mcp`，然后在对应架构 macOS 上运行：

```bash
npm run dist:mac:arm64
npm run dist:mac:x64
```

产物输出到 `desktop/dist/`。Release 流程负责二进制暂存、DMG/Setup 打包、挂载校验和 ad-hoc 签名；Apple notarization 尚未接入。
