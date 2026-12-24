# Runs the test scripts at the same time; each uses its own temporary folder.
$jobs = 'store', 'mcp', 'wiki' | ForEach-Object {
    Start-ThreadJob -ArgumentList "$PSScriptRoot/$_.ps1" { param($t) "== $t"; pwsh -NoProfile -File $t; if ($LASTEXITCODE) { throw "$t failed" } }
}
$null = $jobs | Wait-Job
$jobs | Receive-Job -ErrorAction Continue
exit [int][bool]($jobs | Where-Object State -ne 'Completed')
