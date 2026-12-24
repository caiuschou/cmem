# MCP protocol, live import, takeover, crash safety.
. $PSScriptRoot/common.ps1
$f = "$dirA/s1.jsonl"
Add-Text $f (Rec 'u1' 's1' 'user' '历史会话 pelican')
Add-Text "$dirB/s2.jsonl" (Rec 'v1' 's2' 'user' 'other pelican' $cwdB)
Add-Text "$dirA/cur.jsonl" (Rec 'c1' 'cur' 'user' 'current pelican')

function Start-Server {
    $i = [Diagnostics.ProcessStartInfo]::new($exe)
    '--db', $db, '--root', $root, 'serve' | ForEach-Object { $i.ArgumentList.Add($_) }
    $i.RedirectStandardInput = $i.RedirectStandardOutput = $i.RedirectStandardError = $true
    $i.StandardInputEncoding = $i.StandardOutputEncoding = [Text.UTF8Encoding]::new($false)
    if ($env:SERVE_ASAN_OPTIONS) { $i.Environment['ASAN_OPTIONS'] = $env:SERVE_ASAN_OPTIONS }
    $i.Environment['CLAUDE_PROJECT_DIR'] = $cwdA; $i.Environment['CLAUDE_CODE_SESSION_ID'] = 'cur'
    $p = [Diagnostics.Process]::Start($i); $p | Add-Member Log $p.StandardError.ReadToEndAsync() -PassThru
}
$script:id = 0
function Rpc($p, $method, $params = @{}) {
    $script:id++
    $p.StandardInput.Write((@{ jsonrpc = '2.0'; id = $script:id; method = $method; params = $params } | ConvertTo-Json -Depth 9 -Compress) + "`n")
    $p.StandardInput.Flush()
    $t = $p.StandardOutput.ReadLineAsync(); if (-not $t.Wait(10000)) { throw "no reply to $method" }
    $t.Result | ConvertFrom-Json -Depth 30
}
function Tool($p, $name, $a) { (Rpc $p 'tools/call' @{ name = $name; arguments = $a }).result }

$p = Start-Server
$r = Rpc $p 'initialize' @{ protocolVersion = '2025-06-18'; capabilities = @{} }
Check 'initialize' ($r.result.protocolVersion -eq '2025-06-18' -and $r.result.serverInfo.name -eq 'cmem' -and $r.id -eq 1)
$p.StandardInput.Write("{`"jsonrpc`":`"2.0`",`"method`":`"notifications/initialized`"}`n")
Check 'four tools' ((Rpc $p 'tools/list').result.tools.Count -eq 4)
Check 'unknown method' ((Rpc $p 'nope').error.code -eq -32601)
Check 'unknown tool' ((Rpc $p 'tools/call' @{ name = 'x' }).error.code -eq -32602)

$t = (Tool $p 'sessions_search' @{ query = 'pelican' }).content[0].text
Check 'default scope: current project, not current session' ($t -match 'session=s1' -and $t -notmatch 'session=s2|session=cur') $t
$t = (Tool $p 'sessions_search' @{ query = 'pelican'; project = 'all'; include_current = $true }).content[0].text
Check 'widened scope' ($t -match 'session=s1' -and $t -match 'session=s2' -and $t -match 'session=cur')
Check 'project by path' ((Tool $p 'sessions_search' @{ query = 'pelican'; project = ($cwdB -replace '\\', '/').ToUpper() + '/' }).content[0].text -match 'session=s2')
$eid = [int]([regex]::Match($t, '#(\d+)[^\n]*session=s1').Groups[1].Value)
Check 'read around' ((Tool $p 'sessions_read' @{ around = $eid }).content[0].text -match '<==[\s\S]*历史会话')
Check 'read event' ((Tool $p 'sessions_read' @{ event_id = $eid }).content[0].text -match '历史会话')
Check 'list' ((Tool $p 'sessions_list' @{}).content[0].text -match 's1' )
Check 'query' ((Tool $p 'sessions_query' @{ sql = 'select count(*) n from events' }).content[0].text -match '3')
$r = Tool $p 'sessions_query' @{ sql = 'drop table events' }
Check 'write is refused' ($r.isError -and $r.content[0].text -match 'not authorized')

# Live import, seen from a separate read-only process so the pre-query sync plays no part.
$ms = foreach ($k in 1..8) {
    Add-Text $f (Rec "live$k" 's1' 'user' "live$k flamingo"); $sw = [Diagnostics.Stopwatch]::StartNew()
    while ((Sql "select count(*) from events where uuid='live$k'") -ne '1' -and $sw.ElapsedMilliseconds -lt 8000) { }
    $sw.ElapsedMilliseconds
}
Check "live import (ms: $($ms -join ' '))" (($ms | Measure-Object -Maximum).Maximum -lt 3000)
Add-Text $f (Rec 'now' 's1' 'user' 'instant ostrich')
Check 'a query sees a line written just before it' ((Tool $p 'sessions_search' @{ query = 'ostrich' }).content[0].text -match 's1')
New-Item -ItemType Directory "$root/D--new" | Out-Null; Add-Text "$root/D--new/n1.jsonl" (Rec 'n1' 'n1' 'user' 'fresh project')
$sw = [Diagnostics.Stopwatch]::StartNew()
while ((Sql "select count(*) from events where uuid='n1'") -ne '1' -and $sw.ElapsedMilliseconds -lt 8000) { }
Check 'new project folder is picked up' ($sw.ElapsedMilliseconds -lt 8000)

# Kill the server in the middle of a burst; a second one takes over.
$p2 = Start-Server; $null = Rpc $p2 'ping'
$fs = [IO.File]::Open($f, 'Append', 'Write', 'ReadWrite, Delete')
foreach ($k in 1..3000) {
    $b = [Text.Encoding]::UTF8.GetBytes((Rec "k$k" 's1' 'user' "burst $k")); $fs.Write($b, 0, $b.Length); $fs.Flush()
    if ($k -eq 1500) { $p.Kill(); $p.WaitForExit() }
}
$fs.Close(); $sw.Restart()
while ((Sql "select count(*) from events where uuid like 'k%'") -ne '3000' -and $sw.ElapsedMilliseconds -lt 15000) { Start-Sleep -Milliseconds 100 }
# A project folder that arrives complete, with a transcript already inside.
New-Item -ItemType Directory "$tmp/moved/s9/subagents" | Out-Null
Add-Text "$tmp/moved/s9.jsonl" (Rec 'm1' 's9' 'user' 'moved in'); Add-Text "$tmp/moved/s9/subagents/agent-z.jsonl" (Rec 'm2' 's9' 'user' 'moved in too')
$takeover = Sql "select count(*) from events where uuid like 'k%'"
Move-Item "$tmp/moved" "$root/D--moved"; $sw.Restart()
while ((Sql "select count(*) from events where session_id='s9'") -ne '2' -and $sw.ElapsedMilliseconds -lt 8000) { Start-Sleep -Milliseconds 50 }
$moved = $sw.ElapsedMilliseconds
Check 'kill and takeover: every line exactly once' ($takeover -eq '3000')
Check "folder moved in is picked up (ms: $moved)" ($moved -lt 8000)
Check 'database is intact' ((Sql "select count(*) from events_fts where events_fts match 'burst'") -eq '3000')
$p2.StandardInput.Close()
Check 'exits when stdin closes' ($p2.WaitForExit(10000) -and $p2.ExitCode -eq 0) $(if ($p2.HasExited) { $p2.Log.Result })
Finish
