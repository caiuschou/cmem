# Import, tokenizer, search, SQL safety, forget.
. $PSScriptRoot/common.ps1
$f = "$dirA/s1.jsonl"
Add-Text $f (Rec 'u1' 's1' 'user' '如何做到实时写入数据库？我们用sqlite存')
Add-Text $f (Rec 'u2' 's1' 'assistant' @(@{ type = 'text'; text = 'Use ReadDirectoryChangesW and call load_offset() in src/ingest.c' }))
Add-Text $f (Rec 'u3' 's1' 'assistant' @(@{ type = 'tool_use'; id = 't'; name = 'Bash'; input = @{ command = 'git status zebra'; n = 3 } }))
Add-Text $f (Rec 'u4' 's1' 'user' @(@{ type = 'tool_result'; tool_use_id = 't'; content = @(@{ type = 'text'; text = 'giraffe output' }) }))
Add-Text $f "{`"type`":`"ai-title`",`"aiTitle`":`"generated`",`"sessionId`":`"s1`"}`n"
Add-Text $f "{`"type`":`"custom-title`",`"customTitle`":`"我的标题`",`"sessionId`":`"s1`"}`n"
Add-Text $f "{`"type`":`"ai-title`",`"aiTitle`":`"generated2`",`"sessionId`":`"s1`"}`n"
Add-Text $f "{`"type`":`"api-request`",`"sessionId`":`"s1`"}`nnot json`n"
Add-Text "$dirA/s1/subagents/agent-x9.jsonl" (Rec 'u1' 's1' 'assistant' 'subagent walrus')
Add-Text "$dirB/s2.jsonl" (Rec 'v1' 's2' 'user' '另一个项目的记忆 secretword' $cwdB)

$o = Cmem import
if (-not $IsWindows) { Check 'database is private to the user' ((Get-Item $db).UnixMode -eq '-rw-------') (Get-Item $db).UnixMode }
Check 'import counts' ($o -match '6 events added, 0 duplicates \(0 with different text\), 1 other records skipped, 1 unreadable') $o
Check 'repeat import adds nothing' ((Cmem import) -match '0\.0 MB[\s\S]*\n0 events added')
Check 'user title wins' ((Sql "select title from sessions where id='s1'") -eq '我的标题')
Check 'subagent is separate' ((Sql "select count(*) from events where agent='x9'") -eq '1')
Check 'raw is the original line' ((Sql "select count(*) from events where json_extract(raw,'$.uuid')=uuid") -eq '6')

foreach ($q in '实时', '写入数据库', '实时写入', '库', '存', '用sqlite', 'SQLITE', 'ReadDirectoryChangesW', 'directory', 'load_offset', 'ingest.c', 'src/ingest.c') {
    Check "search $q" ((Cmem search $q) -match 'session=s1' -and (Cmem search $q) -notmatch 'partial') }
Check 'no false CJK hit' ((Cmem search '时实') -match 'No matches')
Check 'partial fallback' ((Cmem search '实时 天气') -match 'partial[\s\S]*session=s1')
Check 'tool calls hidden by default' ((Cmem search zebra) -match 'No matches')
Check 'tool calls with --all' ((Cmem search zebra --all) -match 'tool_use Bash')
Check 'tool result with --all' ((Cmem search giraffe --all) -match 'tool_result')
Check 'FTS syntax is inert' ((Cmem search 'sqlite" OR (*') -notmatch 'error')
Check 'punctuation only' ((Cmem search '!!!') -match 'no searchable words')

# half lines, multi-byte split, huge line, replaced file, lone surrogate
$line = Rec 'u5' 's1' 'user' '半行企鹅'
Add-Text $f $line.Substring(0, 40); $null = Cmem import
Check 'half line waits' ((Sql "select count(*) from events where uuid='u5'") -eq '0')
Add-Text $f $line.Substring(40); $null = Cmem import
Check 'half line completes' ((Cmem search '企鹅') -match 'session=s1')
Add-Text $f (Rec 'u6' 's1' 'user' ('x' * 9MB + ' endmarker')); Add-Text $f (Rec 'u7' 's1' 'user' 'after big'); $null = Cmem import
Check '9 MB line' ((Sql "select length(body)>9000000 from events where uuid='u6'") -eq '1' -and (Cmem search 'endmarker') -match 's1')
Check 'line after it' ((Cmem search 'after big') -match 's1')
Add-Text $f "{`"type`":`"user`",`"uuid`":`"u8`",`"sessionId`":`"s1`",`"message`":{`"content`":`"bad \ud800 surrogate`"}}`n"
$null = Cmem import; Check 'lone surrogate' ((Cmem search 'surrogate') -match 's1')
$n = Sql 'select count(*) from events'
$old = [IO.File]::ReadAllText($f)
[IO.File]::WriteAllText($f, (Rec 'n0' 's1' 'user' 'rewritten heron') + $old)
$o = Cmem import; Check 'rewritten file is re-read without duplicates' ((Sql 'select count(*) from events') -eq ([int]$n + 1)) $o

foreach ($q in 'delete from events', 'update events set body=1', "attach 'x.db' as x", 'pragma table_info(events)', 'select 1; select 2', 'create table t(a)', "insert into events_fts(events_fts) values('rebuild')") {
    Check "sql refused: $q" ((Cmem sql $q) -match 'not authorized|prohibited|exactly one|SQL error') }
Check 'sql FTS works' ((Cmem sql "select count(*) from events_fts where events_fts match '""实时""'") -match "`n1`r?`n")
$t = Get-Date; $o = Cmem sql 'with recursive c(x) as (select 1 union all select x+1 from c) select count(*) from c'
Check 'runaway SQL is stopped' ($o -match 'longer than 5 s' -and ((Get-Date) - $t).TotalSeconds -lt 8) $o

Check 'forget' ((Cmem forget s2) -match '1 events erased')
Check 'forgotten is not searchable' ((Cmem search secretword) -match 'No matches')
Add-Text "$dirB/s2.jsonl" (Rec 'v2' 's2' 'user' 'secretword again'); $null = Cmem import
Check 'forgotten stays out' ((Cmem search secretword) -match 'No matches')
$bytes = [Text.Encoding]::Latin1.GetString([IO.File]::ReadAllBytes($db))
Check 'forgotten text is gone from the file' (-not $bytes.Contains('secretword'))
$null = Cmem rebuild; Check 'index rebuild' ($LASTEXITCODE -eq 0 -and (Cmem search '企鹅') -match 's1')

# four imports at once into a new database
$db = "$tmp/data/par.db"
foreach ($s in 1..100) { Add-Text "$dirB/p$s.jsonl" ((1..20 | ForEach-Object { Rec "p$_" "sp$s" 'user' "row $_" }) -join '') }
$quiet = $IsWindows ? @{ WindowStyle = 'Hidden' } : @{ RedirectStandardOutput = '/dev/null' }
1..4 | ForEach-Object { Start-Process $exe -ArgumentList '--db', $db, '--root', $root, 'import' -PassThru @quiet } | Wait-Process -Timeout 60
$a = Sql 'select count(*) from events'; $b = Sql 'select count(*) from (select distinct session_id,agent,uuid from events)'
$null = Cmem import; $c = Sql 'select count(*) from events'
Check 'concurrent imports: no duplicates, nothing lost' ($a -eq $b -and $a -eq $c -and [int]$a -gt 2000) "$a $b $c"
Finish
