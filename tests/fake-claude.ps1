# Stands in for `claude -p` in tests/wiki.ps1: plays each role with real calls to the server it is given.
$prompt = [Console]::In.ReadToEnd()
$cfg = $null
for ($i = 0; $i -lt $args.Count; $i++) { if ($args[$i] -eq '--mcp-config') { $cfg = Get-Content -Raw $args[$i + 1] | ConvertFrom-Json } }
Add-Content -LiteralPath $env:FAKE_LOG -Value (($args | ForEach-Object { "<$_>" }) -join ' ')
if ($cfg) {
    $srv = $cfg.mcpServers.cmem
    $si = [Diagnostics.ProcessStartInfo]::new($srv.command)
    $srv.args | ForEach-Object { $si.ArgumentList.Add($_) }
    if ($srv.env) { $si.Environment['CLAUDE_PROJECT_DIR'] = $srv.env.CLAUDE_PROJECT_DIR }
    $si.RedirectStandardInput = $si.RedirectStandardOutput = $true
    $si.StandardInputEncoding = $si.StandardOutputEncoding = [Text.UTF8Encoding]::new($false)
    $p = [Diagnostics.Process]::Start($si)
}
$n = 0
function Tool($name, $a) {
    $script:n++
    $p.StandardInput.WriteLine((@{ jsonrpc = '2.0'; id = $script:n; method = 'tools/call'; params = @{ name = $name; arguments = $a } } | ConvertTo-Json -Depth 9 -Compress))
    $p.StandardInput.Flush()
    (($p.StandardOutput.ReadLine() | ConvertFrom-Json).result.content)[0].text
}
$fail = $false; $out = 'done'
if ($prompt -match 'You consolidate') {
    if ($env:FAKE_FAIL) { $fail = $true }
    else {
        $from = [regex]::Matches($prompt, 'session_id=(\S+) from_id=(\d+)')
        foreach ($s in $from) {
            $id = [int]$s.Groups[2].Value
            # only the "findable" style writes down the fact that the check asks for
            $good = $prompt -match 'finding things'
            $null = Tool 'wiki_write' @{ page = "about-$($s.Groups[1].Value)"; title = 'Deploy target'; refs = @($id)
                summary = $good ? 'Deploys go to harbour-7' : 'Something about deploys'; body = 'See [[other]].'; hot = $true }
        }
        $null = Tool 'wiki_set_index' @{ pages = @($from | ForEach-Object { "about-$($_.Groups[1].Value)" }) }
    }
} elseif ($prompt -match 'You write test questions') {
    $id = [int][regex]::Match($prompt, 'from_id=(\d+)').Groups[1].Value
    $null = Tool 'check_add' @{ question = 'Where do deploys go?'; gold = 'harbour-7'; refs = @($id) }
} elseif ($prompt -match '^The user is working in') { $out = Tool 'wiki_search' @{ query = 'deploy' } }
elseif ($prompt -match 'strict examiner') {
    $r = foreach ($m in [regex]::Matches($prompt, '(?s)--- id (\d+)\nQuestion: .*?\nCorrect answer: (.*?)\nAnswer: (.*?)(?=\n--- id|$)')) {
        "{`"id`":$($m.Groups[1].Value),`"score`":$($m.Groups[3].Value.Contains($m.Groups[2].Value) ? 2 : 0)}"
    }
    $out = "Scores: [$($r -join ',')]"
}
if ($cfg) { $p.StandardInput.Close(); $p.WaitForExit() }
'a warning line that comes first'
@{ x = 1 } | Out-Null
'{"duration_ms":1,"subtype":"' + ($fail ? 'error_max_budget_usd' : 'success') + '","is_error":' + ($fail ? 'true' : 'false') +
    ',"num_turns":3,"total_cost_usd":0.01,"result":' + (ConvertTo-Json "$out") + ',"type":"result"}'
