# Notes derived from the log: tools, limits, session start text, forget, and the dream loop with a stand-in for claude.
. $PSScriptRoot/common.ps1
$f = "$dirA/s1.jsonl"
Add-Text $f (Rec 'a1' 's1' 'user' '我们的部署目标是哪里？')
Add-Text $f (Rec 'a2' 's1' 'assistant' 'Deploys go to harbour-7 since Monday.')
Add-Text $f (Rec 'a3' 's1' 'user' 'thanks, remember that')
Add-Text $f (Rec 'a4' 's1' 'assistant' 'ok')
Add-Text $f (Rec 'a5' 's1' 'user' @(@{ type = 'tool_result'; tool_use_id = 't'; content = 'tool says otter' }))
Add-Text "$dirB/s2.jsonl" (Rec 'b1' 's2' 'user' 'unrelated secretword' $cwdB)
$null = Cmem import
$e1 = [int](Sql "select id from events where uuid='a2'"); $eTool = [int](Sql "select id from events where uuid='a5'"); $eB = [int](Sql "select id from events where uuid='b1'")

# ---- tools, on the store that a first dream would use
$claude = "$tmp/fake" + ($IsWindows ? '.cmd' : ''); $fake = "$PSScriptRoot/fake-claude.ps1"
if ($IsWindows) { Set-Content $claude "@pwsh -NoProfile -File `"$fake`" %*" } else { Set-Content $claude "#!/bin/sh`nexec pwsh -NoProfile -File '$fake' `"`$@`""; chmod +x $claude }
$env:CMEM_CLAUDE = $claude; $env:FAKE_LOG = "$tmp/fake.log"
Check 'no notes at first' ((Cmem wiki) -match 'No notes yet')
$env:FAKE_FAIL = '1'; $o = Cmem dream; $env:FAKE_FAIL = $null
Check 'a failed dream changes nothing' ($o -match 'error_max_budget_usd' -and $o -match 'nothing changed' -and (Cmem wiki) -match 'No notes yet') $o
$o = Cmem dream
Check 'first dream' ($o -match 'Store \d+ is active' -and $o -match 'Cost: \$0\.01') $o
Check 'claude gets no built-in tools and no settings' ((Get-Content $env:FAKE_LOG)[-1] -match '<--setting-sources> <> ' -and (Get-Content $env:FAKE_LOG)[-1] -match '<--tools> <> ') (Get-Content $env:FAKE_LOG)[-1]
Check 'seen sessions are not consolidated twice' ((Cmem dream) -match 'Nothing new')
Check 'nothing is left beside the database' (@(Get-ChildItem "$tmp/data" -Directory).Count -eq 0)
$store = [int][regex]::Match($o, 'Store (\d+) is active').Groups[1].Value

$d = Start-Server '--role', 'dream', '--store', $store, '--frozen'
function W($a) { Tool $d 'wiki_write' $a }
$ok = @{ page = 'Deploy Target'; title = '部署目标'; summary = '部署到 harbour-7'; body = 'Was elsewhere. [[about-s1]] [[missing]]'; refs = @($e1); project = $cwdA; hot = $true }
$r = W $ok; Check 'write' (-not $r.isError -and (Text $r) -match 'Created \[\[deploy-target\]\]') (Text $r)
Check 'replace keeps one page' ((Text (W $ok)) -match 'Replaced')
foreach ($bad in @{ n = 'no refs'; a = @{ refs = @() } }, @{ n = 'refs to nothing'; a = @{ refs = @(999999) } }, @{ n = 'a credential'; a = @{ body = 'key glpat-abcdefgh1234' } },
    @{ n = 'a hot page backed by tool output only'; a = @{ refs = @($eTool) } }, @{ n = 'a long summary'; a = @{ summary = '长' * 401 } }, @{ n = 'a bad name'; a = @{ page = 'a[[b' } }) {
    $a = $ok.Clone(); $bad.a.GetEnumerator() | ForEach-Object { $a[$_.Key] = $_.Value }; $a.page ??= 'x'
    Check "refused: $($bad.n)" (W $a).isError
}
$null = W @{ page = 'only-b'; title = 'B'; summary = 'fact for project b'; body = ''; refs = @($eB); project = $cwdB; hot = $true }
$null = W @{ page = 'old'; title = 'Old'; summary = 'expired fact'; body = ''; refs = @($e1); hot = $true; expires = '2020-01-01T00:00:00Z' }
$t = Text (Tool $d 'wiki_read' @{ page = 'deploy-target' })
Check 'read: links, evidence' ($t -match 'links to: about-s1, missing \(no such page\)' -and $t -match "#$e1 .*session=s1 Deploys go to harbour-7") $t
Check 'backlinks' ((Text (Tool $d 'wiki_links' @{ page = 'about-s1' })) -match 'linked from: deploy-target')
Check 'index' ((Text (Tool $d 'wiki_set_index' @{ pages = @('deploy-target', 'nope') })) -match 'No page nope\. 1 topics')
$d.StandardInput.Close(); $null = $d.WaitForExit(10000)

$p = Start-Server; $i = (Rpc $p 'initialize').result.instructions
Check 'session start: facts with evidence, topics' ($i -match "部署到 harbour-7 \[#$e1\]" -and $i -match 'Topics[^\n]*\n- deploy-target: 部署目标') $i
Check 'session start: no expired facts, no other project' ($i -notmatch 'expired fact|project b')
Check 'context command shows the same' ((Cmem context $cwdA).Replace("`r", '').Trim() -eq $i.Trim())
$names = (Rpc $p 'tools/list').result.tools.name -join ' '
Check 'a session can read and remark, not write' ($names -match 'wiki_search wiki_list wiki_read wiki_links wiki_note$') $names
Check 'write tool is refused in a session' ((Rpc $p 'tools/call' @{ name = 'wiki_write'; arguments = $ok }).error.code -eq -32602)
$t = Text (Tool $p 'sessions_search' @{ query = 'harbour' })
Check 'search puts matching notes above the log' ($t -match "^\[\[[^\n]*evidence: #$e1[\s\S]*Below: the log itself\)\n#$e1") $t
Check 'notes tables cannot be read by SQL' ((Tool $p 'sessions_query' @{ sql = 'select gold from w_checks' }).isError)
Check 'contradiction needs a page' (Tool $p 'wiki_note' @{ text = 'x'; contradicts = $true }).isError
$null = Tool $p 'wiki_note' @{ text = 'it moved to harbour-9'; page = 'deploy-target'; contradicts = $true; event_id = $e1 }
$p.StandardInput.Close(); $null = $p.WaitForExit(10000)
Check 'server exits cleanly' ($p.ExitCode -eq 0) $p.Log.Result
Check 'a disputed fact is no longer shown' ((Cmem context $cwdA) -notmatch '部署到' -and (Cmem wiki deploy-target) -match 'DISPUTED')

# many facts: the text stays under the 2048 units that Claude Code keeps
$d = Start-Server '--role', 'dream', '--store', $store, '--frozen'
foreach ($k in 1..15) { $null = W @{ page = "f$k"; title = "标题 $k"; summary = "事实 $k " + ('很长' * 90); body = ''; refs = @($e1); hot = $true } }
$null = Tool $d 'wiki_set_index' @{ pages = @(1..15 | ForEach-Object { "f$_" }) }
Check 'remarks reach the next dream' ((Text (Tool $d 'wiki_notes' @{})) -match 'CONTRADICTS \[\[deploy-target\]\][\s\S]*harbour-9')
$d.StandardInput.Close(); $null = $d.WaitForExit(10000)
$c = (Cmem context $cwdA).Replace("`r", '').Trim()
Check "session start text is limited ($($c.Length))" ($c.Length -le 2000 -and $c.Length -gt 1400 -and $c -match 'Facts:[\s\S]*Topics')

# ---- closed loop
$o = Cmem dream --variants 2; Check 'comparing needs checks' ($o -match 'checks add')
Check 'checks from the log' ((Cmem checks add 1) -match '1 checks added' -and (Cmem checks) -match 'Where do deploys go')
'[{"question":"Which harbour?","gold":"harbour-7","cwd":"x"},{"question":"bad"}]' | Set-Content "$tmp/c.json"
Check 'checks from a file' ((Cmem checks import "$tmp/c.json") -match '1 checks added')
Check 'notes off' ((Cmem wiki use 0) -match 'off' -and (Cmem context $cwdA) -notmatch 'Facts')
$o = Cmem dream --variants 3
Check 'the variant with the lowest error wins' ($o -match 'findable' -and $o -match 'error 0\.000[^\n]*<- best' -and $o -match 'log only +error 1\.000' -and $o -match 'Scored on 2 checks' -and (Cmem wiki) -match 'harbour-7') $o
Add-Text $f ((1..4 | ForEach-Object { Rec "c$_" 's1' 'user' "more $_" }) -join '')
$before = [regex]::Match((Cmem wiki), 'store (\d+)  active').Groups[1].Value
$o = Cmem dream --replay
Check 'a dream that makes things worse is not kept' ($o -match 'What was active is still the best' -and (Cmem wiki) -match "store $before  active") $o
Check 'an unknown store is refused' ((Cmem wiki use 999) -match 'no such store' -and (Cmem wiki) -match "store $before  active")

$null = Cmem forget s1
Check 'forget removes what was derived from the session' ((Cmem wiki) -notmatch 'harbour' -and (Cmem checks) -notmatch 'Where do deploys go')
$null = Cmem forget s2; $null = Cmem checks drop all
$bytes = [Text.Encoding]::UTF8.GetString([IO.File]::ReadAllBytes($db))
Check 'and from the file' (-not ($bytes.Contains('Deploys go to harbour-7') -or $bytes.Contains('fact for project b')))
Finish
