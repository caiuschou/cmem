$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $false
[Console]::OutputEncoding = [Text.UTF8Encoding]::new($false)
$exe = Join-Path $PSScriptRoot "../build/cmem$($IsWindows ? '.exe' : '')" | Resolve-Path | ForEach-Object Path
$tmp = Join-Path ([IO.Path]::GetTempPath()) "cmem-test-$([guid]::NewGuid().ToString('N'))"
$root = "$tmp/projects"; $db = "$tmp/data/t.db"
$cwdA, $cwdB = $IsWindows ? ('D:\proj\a', 'D:\proj\b') : ('/proj/a', '/proj/b')
$dirA, $dirB = $cwdA, $cwdB | ForEach-Object { "$root/$($_ -replace '[^a-zA-Z0-9]', '-')" } # as Claude Code names them
New-Item -ItemType Directory "$dirA/s1/subagents", $dirB | Out-Null
$script:failed = 0

function Check($name, $cond, $detail = '') {
    if ($cond) { "  ok    $name" } else { $script:failed++; "  FAIL  $name  $detail" }
}
function Add-Text($path, $text) {
    $fs = [IO.File]::Open($path, 'Append', 'Write', 'ReadWrite, Delete')
    $b = [Text.Encoding]::UTF8.GetBytes($text); $fs.Write($b, 0, $b.Length); $fs.Close()
}
function Rec($uuid, $sid, $role, $content, $cwd = $cwdA, $ts = '2026-12-01T10:00:00.000Z') {
    (@{ type = $role; uuid = $uuid; sessionId = $sid; cwd = $cwd; timestamp = $ts
        message = @{ role = $role; content = $content } } | ConvertTo-Json -Depth 20 -Compress) + "`n"
}
function Cmem { & $exe --db $db --root $root @args 2>&1 | Out-String }
function Sql($q) { ((Cmem sql $q) -split "`r?`n")[1] }
function Start-Server([string[]]$more = @(), $exe = $exe, $db = $db, $root = $root, $cwd = $cwdA) {
    $i = [Diagnostics.ProcessStartInfo]::new($exe)
    @('--db', $db, '--root', $root) + $more + 'serve' | ForEach-Object { $i.ArgumentList.Add($_) }
    $i.RedirectStandardInput = $i.RedirectStandardOutput = $i.RedirectStandardError = $true
    $i.StandardInputEncoding = $i.StandardOutputEncoding = [Text.UTF8Encoding]::new($false)
    if ($env:SERVE_ASAN_OPTIONS) { $i.Environment['ASAN_OPTIONS'] = $env:SERVE_ASAN_OPTIONS }
    $i.Environment['CLAUDE_PROJECT_DIR'] = $cwd; $i.Environment['CLAUDE_CODE_SESSION_ID'] = 'cur'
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
function Text($r) { $r.content[0].text }
function Finish {
    Remove-Item -Recurse -Force $tmp -ErrorAction SilentlyContinue
    if ($script:failed) { "$($script:failed) FAILED"; exit 1 } else { 'all passed'; exit 0 }
}
