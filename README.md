# cmem

给 Claude Code 用的原始日志记忆，C 语言实现。它把 `~/.claude/projects` 下的会话日志原样存进 SQLite，再通过 MCP 让 Claude 自己检索。不抽取、不摘要。

支持 Windows、Linux 和 macOS。其他 Unix 系统应当也能编译，但没有测试，实时写入改为每 2 秒扫描一次。

## 构建

产物都是单个可执行文件。

**Windows**：需要 VS 2022 Build Tools（C++ 组件），产物是 `build\cmem.exe`。

```powershell
.\build.bat
```

**Linux / macOS**：需要 C 编译器和 GNU make（macOS 装 Xcode Command Line Tools 即可），产物是 `build/cmem`。

```sh
make
make install PREFIX=~/.local
```

也可以在 GitHub Actions 每次运行的 Artifacts 里下载编译好的版本：`linux-x64`、`macos-universal`、`windows-x64`。macOS 版没有签名，从浏览器下载后要先运行 `xattr -d com.apple.quarantine cmem`。

## 使用

```sh
cmem import            # 导入全部日志，可重复执行
cmem search 实时写入    # 加 --all 则包括工具调用、工具输出和子代理
cmem read 123          # 查看某条记录的上下文
cmem help              # 全部命令
```

数据库默认在 `~/.cmem/cmem.db`，用 `--db` 或环境变量 `CMEM_DB` 修改。

接入 Claude Code（所有项目可用，路径换成实际的绝对路径）：

```sh
claude mcp add --scope user cmem -- /path/to/cmem serve
claude mcp add --scope user cmem -- C:\path\to\cmem.exe --db D:\path\to\cmem.db serve
```

移除：`claude mcp remove --scope user cmem`

## MCP 工具

| 工具 | 作用 |
|---|---|
| `sessions_search` | 全文搜索。默认只搜当前项目、主会话、对话文字，不含当前会话 |
| `sessions_read` | 读原文：某条记录前后、整个会话，或单条全文 |
| `sessions_list` | 按项目、时间列会话 |
| `sessions_query` | 单条只读 SQL，最多 200 行、5 秒 |

## 设计要点

- **实时写入**：`serve` 监听日志目录（Windows 用 `ReadDirectoryChangesW`，Linux 用 inotify，macOS 用 FSEvents），每 2 秒轮询活跃文件兜底；每次查询前再同步一次。多个 `serve` 同时运行时只有一个负责监听，它退出后由其他进程接管。
- **不丢不重**：数据与文件偏移在同一事务提交；唯一键是（会话、子代理、uuid）。
- **中文检索**：自定义 FTS5 分词器，中文按相邻两字切分，英文按词切分，并拆开 camelCase。
- **只追加**：触发器禁止修改和删除 `events`，唯一例外是 `cmem forget <会话 id>`。
- **平台差异**：都在 `src/plat.h` 后面，实现是 `plat_win.c` 和 `plat_posix.c`。
- **日志格式**：这是 Claude Code 的内部格式，可能随版本变化。相关代码集中在 `src/ingest.c` 的 `extract_body` 和 `import_line`，原始 JSON 保存在 `events.raw`。

## 隐私

数据库是未加密的明文，包含会话里出现过的一切，也包括密钥，Linux 和 macOS 上文件权限是 0600。它不会随 Claude Code 清理旧日志而删除。`forget` 只清除数据库中的内容，不会动 Claude Code 自己的日志文件。

## 测试

需要 PowerShell 7（三个平台都有）。先构建，再运行：

```sh
pwsh tests/all.ps1
```

依赖：SQLite 3.55.0（公有领域）、yyjson 0.13.0（MIT），源码在 `vendor/`。
