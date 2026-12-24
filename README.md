# cmem

给 Claude Code 用的原始日志记忆，C 语言实现，思路来自 [The bitter lesson for agent memory](https://hatchery.build/blog/the-bitter-lesson-for-agent-memory)。它把 `~/.claude/projects` 下的会话日志原样存进 SQLite，再通过 MCP 让 Claude 自己检索。日志永不改写；在它之上可以选用一层派生笔记（见下文），随时能关掉或重做。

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

也可以在 [Releases](https://github.com/caiuschou/cmem/releases) 下载编译好的版本：`windows-x64`、`linux-x64`、`linux-arm64`（glibc 2.35 及以上）、`macos-universal`。macOS 版没有签名，从浏览器下载后要先运行 `xattr -d com.apple.quarantine cmem`。

发布新版本：改 `src/cmem.h` 里的 `CMEM_VERSION`，提交后推送同名标签（如 `v0.2.0`）。Actions 在所有平台测试通过后创建 Release。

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
| `sessions_describe` | 一个会话的日志里有什么：事件类型、数量、id 范围、压缩点、样例。默认是当前会话，用来找回上下文压缩后丢掉的细节 |
| `wiki_search` `wiki_list` `wiki_read` `wiki_links` | 查派生笔记（有笔记时才出现） |
| `wiki_note` | 给下次整理留言；指出某页有误时，那一页立即不再当作事实展示 |

## 派生笔记（可选）

**用 Opus 这类强模型时，建议先不开**：实测没有收益，见[测评](#测评)。弱一些的模型可能有用，还没有测过。

| 层 | 内容 | 代价 |
|---|---|---|
| L0 | 少量常用事实，写进每个新会话的开头，带事件号 | 不用查 |
| L1 | 主题索引和笔记摘要；`sessions_search` 也会把匹配的笔记排在最前 | 一步到原文 |
| L2 | 原始日志 | 搜索 |

```sh
cmem dream                   # 整理最近 5 个没整理过的会话
cmem checks add 5            # 让 claude 从日志出 5 道有标准答案的题
cmem dream --variants 3      # 写 3 个版本，各自答题，留错误率最低的
cmem wiki                    # 看笔记和各个版本
cmem wiki use 0              # 关掉笔记；换成版本号则退回那一版
cmem context                 # 看新会话开头会读到什么
```

- **要花钱**：`dream` 和 `checks add` 会启动 `claude -p`，用你的 Claude 登录，结束时打印费用。cmem 不会自己启动它们。`--budget` 限制每次运行的金额，默认 3 美元；一次 `--variants 3` 是 3 次整理，加上每道题最多 4 次回答，再加 1 次评分。
- **择优**：当前版本（没有笔记时是“只用日志”）也参加比较。新版本错误率更高，或者一样但贵 10% 以上，就不启用。
- **必须有证据**：每页都要引用存在的事件。会进入每个会话开头的事实，至少要有一条用户或助手的原话，只有工具输出不行，以免日志里的外来文字混进来。
- **不存凭据**：写入时会拒绝常见格式的密钥。这只是兜底，不能识别任意密码。
- **不会自动纠错**：新事件推翻旧事实时，要等有人用 `wiki_note` 指出，或下次整理才会改。会过时的事实可以在整理时设过期时间。
- 整理用的 claude 只有 cmem 的工具，不能读写文件或执行命令。

## 测评

2026 年 12 月，用作者自己的历史会话出题，模型是 Opus 5.6，对照标准答案盲评。每题每边只跑一次，样本小，只能看大致差别。

**cmem 和直接用 grep 查日志**（都不用笔记，各 20 题）

| | 简单题 cmem | 简单题 grep | 难题 cmem | 难题 grep |
|---|---|---|---|---|
| 全对 / 半对 | 20 / 0 | 20 / 0 | 19 / 1 | 19 / 1 |
| 总费用 | $3.50 | $7.83 | $7.35 | $14.50 |
| 耗时中位数 | 8 秒 | 27 秒 | 15 秒 | 40 秒 |

准确率打平，cmem 的费用约为一半，速度快两倍多。grep 一边有部分命令因权限被拒，可能拖慢了它。有 3 题是标准答案附注有误或扣了没问到的细节，人工核对后改过判。

**有笔记和只用日志**（同一批 20 道难题，重新作答）

| | 只用日志 | 有笔记 |
|---|---|---|
| 全对 / 半对 | 18 / 2 | 18 / 2 |
| 总费用 | $7.16 | $6.69 |
| 耗时中位数 | 13 秒 | 13 秒 |

每题得分都相同，费用差在误差范围内；生成笔记另花了 $7.99（60 个会话，特意包含了题目涉及的会话，条件偏向笔记）。这一轮保留评分员的原始打分，没有改判，所以“只用日志”比上一轮少一题全对。上面那篇文章在强模型上的结论也是整理没有增益，它测到的提升主要在较弱的模型上。

没有测过：较弱的模型，以及笔记能否让 claude 在没被问到时用上以前的经验。

## 设计要点

- **实时写入**：`serve` 监听日志目录（Windows 用 `ReadDirectoryChangesW`，Linux 用 inotify，macOS 用 FSEvents），每 2 秒轮询活跃文件兜底；每次查询前再同步一次。多个 `serve` 同时运行时只有一个负责监听，它退出后由其他进程接管。
- **不丢不重**：数据与文件偏移在同一事务提交；唯一键是（会话、子代理、uuid）。
- **中文检索**：自定义 FTS5 分词器，中文按相邻两字切分，英文按词切分，并拆开 camelCase。
- **只追加**：触发器禁止修改和删除 `events`，唯一例外是 `cmem forget <会话 id>`。
- **平台差异**：都在 `src/plat.h` 后面，实现是 `plat_win.c` 和 `plat_posix.c`。
- **日志格式**：这是 Claude Code 的内部格式，可能随版本变化。相关代码集中在 `src/ingest.c` 的 `extract_body` 和 `import_line`，原始 JSON 保存在 `events.raw`。

## 隐私

数据库是未加密的明文，包含会话里出现过的一切，也包括密钥，Linux 和 macOS 上文件权限是 0600。它不会随 Claude Code 清理旧日志而删除。`forget` 只清除数据库中的内容（包括引用过该会话的笔记、留言和题目），不会动 Claude Code 自己的日志文件。

## 测试

需要 PowerShell 7（三个平台都有）。先构建，再运行：

```sh
pwsh tests/all.ps1
```

派生笔记的测试用 `tests/fake-claude.ps1` 代替 claude，不花钱。

依赖：SQLite 3.55.0（公有领域）、yyjson 0.13.0（MIT），源码在 `vendor/`。
