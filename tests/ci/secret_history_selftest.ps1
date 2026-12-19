# The CI secrets job's self-test (D00 T05 §6, D00 T07 §10): the history scan it runs,
# `pwsh scripts/leak-scan.ps1 -All -RecordPath <path>`, must find a secret that is only in history, write durable
# redacted deduplicated JSON records with category-aware resolution rules, refuse corrupt/unwritable records cleanly,
# and verify plan.yml's schedule, artifact wiring, SHA-256 pin, and scripts/check-gitleaks-pin.ps1.
#
#   pwsh tests/ci/secret_history_selftest.ps1      (the secrets job in .github/workflows/plan.yml runs it)
$ErrorActionPreference = 'Stop'
$repoRoot = Split-Path (Split-Path $PSScriptRoot)
. (Join-Path $repoRoot 'scripts/lib/scratch.ps1')
$work = New-BosunScratchFolder -Name 'secret-history'
$failed = 0
# Byte-preservation checks compare SHA-256 of the file: decoded text would drop a BOM, and -eq ignores case.
function Get-FileSha([string]$path) { (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash }
function Check([string]$name, [bool]$ok, [string]$detail = '') {
  if ($ok) { "ok   $name" } else { "FAIL $name $detail"; $script:failed++ }
}
$pwsh = (Get-Process -Id $PID).Path
$changed = 'GIT_DIR', 'GIT_WORK_TREE', 'GIT_INDEX_FILE', 'GIT_CONFIG_GLOBAL', 'GIT_CONFIG_NOSYSTEM'
$saved = @{}; foreach ($name in $changed) { $saved[$name] = [Environment]::GetEnvironmentVariable($name) }
foreach ($name in $changed[0..2]) { Remove-Item -LiteralPath "Env:$name" -ErrorAction Ignore }
$env:GIT_CONFIG_GLOBAL = Join-Path $work 'gitconfig'; $env:GIT_CONFIG_NOSYSTEM = '1'
$letters = [char[]]'abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789'
# Built at run time, so no token-shaped literal or deny marker is ever committed.
$token = 'gh' + 'p_' + (-join (1..36 | ForEach-Object { $letters | Get-Random }))
$denyWord = 'bosun_priv_' + (-join (1..12 | ForEach-Object { $letters | Get-Random }))
try {
  git config --global user.name 'Self Test'; git config --global user.email 'self-test@example.invalid'; git config --global init.defaultBranch main
  $repo = Join-Path $work 'history'
  git init -q $repo
  New-Item -ItemType Directory -Path (Join-Path $repo 'scripts') | Out-Null
  Copy-Item -LiteralPath (Join-Path $repoRoot 'scripts/leak-scan.ps1') -Destination (Join-Path $repo 'scripts/leak-scan.ps1')
  function Save([string]$targetRepo, [string]$file, [string]$text) {
    $dest = Join-Path $targetRepo $file
    $parent = Split-Path -Parent $dest
    if ($parent -and -not (Test-Path -LiteralPath $parent)) { New-Item -ItemType Directory -Force -Path $parent | Out-Null }
    [IO.File]::WriteAllText($dest, $text, [Text.UTF8Encoding]::new($false))
  }
  Save $repo 'notes.txt' "notes`n"; git -C $repo add -A; git -C $repo commit -q -m base
  Save $repo 'config.txt' "token = $token`n"; git -C $repo add -A; git -C $repo commit -q -m 'add config'
  $introduced = "$(git -C $repo rev-parse HEAD)"
  git -C $repo rm -q config.txt; git -C $repo commit -q -m 'remove config'
  git -C $repo checkout -q -b side; Save $repo 'side.txt' "side`n"; git -C $repo add -A; git -C $repo commit -q -m side
  git -C $repo checkout -q main; Save $repo 'main.txt' "main`n"; git -C $repo add -A; git -C $repo commit -q -m main
  git -C $repo merge -q --no-commit --no-ff side 2>$null
  if ($LASTEXITCODE) { throw 'the fixture merge could not start, so the merge-resolution case would not be a merge' }
  Save $repo 'resolved.txt' "token = $token`n"; git -C $repo add -A; git -C $repo commit -q -m 'merge side'
  $merged = "$(git -C $repo rev-parse HEAD)"
  Check 'the resolution commit is a merge, with two parents' (@((git -C $repo rev-list --parents -n 1 $merged) -split ' ').Count -eq 3)
  git -C $repo rm -q resolved.txt; git -C $repo commit -q -m 'tidy'
  Check 'the scratch history holds the token behind its tip only' (-not (Test-Path -LiteralPath (Join-Path $repo 'config.txt')) -and -not (Test-Path -LiteralPath (Join-Path $repo 'resolved.txt')))

  # 1. History scan with -RecordPath: refused scan exiting 1 still writes valid redacted JSON holding both findings.
  $dir1 = Join-Path $work 'artifact-run-1'
  New-Item -ItemType Directory -Force -Path $dir1 | Out-Null
  $rec1 = Join-Path $dir1 'secret-findings.json'
  $said = & $pwsh -NoProfile -File (Join-Path $repo 'scripts/leak-scan.ps1') -All -RecordPath $rec1 2>&1 | Out-String; $code = $LASTEXITCODE
  $leaked = $said.Contains($token) -or $said.Contains($token.Substring(4, 12))
  if ($leaked) { "the scan's output is withheld: it holds the synthetic token" } else { "--- the scan's own output, as CI shows it ---"; $said.TrimEnd() }
  Check 'the history scan exits 1' ($code -eq 1) "(exit $code)"
  Check 'it names the commit that added the token, and its file' (-not $leaked -and $said -match "$($introduced.Substring(0, 12)): config\.txt:1: secret \(github-pat\)")
  Check 'it names the merge whose resolution added the token, and its file' ($said -match "$($merged.Substring(0, 12)): resolved\.txt:1: secret \(github-pat\)")
  Check 'and nothing of the token is in its output' (-not $leaked)
  $rawRec1 = if (Test-Path -LiteralPath $rec1) { [IO.File]::ReadAllText($rec1) } else { '' }
  $rec1Leaked = $rawRec1.Contains($token) -or $rawRec1.Contains($token.Substring(4, 12))
  $doc1 = try { $rawRec1 | ConvertFrom-Json -ErrorAction Stop } catch { $null }
  Check 'refused scan exiting 1 writes valid redacted JSON artifact holding both planted findings' ($null -ne $doc1 -and $doc1.schema_version -eq 1 -and @($doc1.findings).Count -eq 2 -and -not $rec1Leaked)
  Check 'both initial findings are open with occurrences = 1 and 64-char SHA-256 ids' ($null -ne $doc1 -and @($doc1.findings | Where-Object { $_.resolution -eq 'open' -and $_.occurrences -eq 1 -and $_.id -match '^[0-9a-f]{64}$' }).Count -eq 2)
  # Independently verify the SHA-256 ID formula: (commit, raw_path, raw_place, rule, fingerprint) joined by NUL.
  $expectedFp = "${introduced}:config.txt:github-pat:1"
  $expectedIdBytes = [Text.UTF8Encoding]::new($false).GetBytes((@($introduced, 'config.txt', '1', 'secret (github-pat)', $expectedFp) -join "`0"))
  $expectedId = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($expectedIdBytes)).ToLowerInvariant()
  $fIntro1 = @($doc1.findings | Where-Object { $_.commit -eq $introduced })
  Check 'finding ID matches independently computed SHA-256 of (commit, raw_path, raw_place, rule, fingerprint)' ($fIntro1.Count -eq 1 -and $fIntro1[0].id -eq $expectedId)

  # 2. Fresh-directory carry-over + dedup + partial -Range / failed scan preservation + tip-removed stays open.
  $dir2 = Join-Path $work 'artifact-run-2'
  New-Item -ItemType Directory -Force -Path $dir2 | Out-Null
  $rec2 = Join-Path $dir2 'secret-findings.json'
  Copy-Item -LiteralPath $rec1 -Destination $rec2
  $null = & $pwsh -NoProfile -File (Join-Path $repo 'scripts/leak-scan.ps1') -Range "$introduced^..$introduced" -RecordPath $rec2 2>&1; $codeRange = $LASTEXITCODE
  $doc2 = [IO.File]::ReadAllText($rec2) | ConvertFrom-Json
  $fIntro = @($doc2.findings | Where-Object { $_.commit -eq $introduced })
  $fMerge = @($doc2.findings | Where-Object { $_.commit -eq $merged })
  Check 'partial -Range scan carried into a fresh directory deduplicates to 2 findings, increments scanned one to 2, and leaves unseen one open' (
    $codeRange -eq 1 -and @($doc2.findings).Count -eq 2 -and
    $fIntro.Count -eq 1 -and $fIntro[0].occurrences -eq 2 -and $fIntro[0].resolution -eq 'open' -and
    $fMerge.Count -eq 1 -and $fMerge[0].occurrences -eq 1 -and $fMerge[0].resolution -eq 'open')

  $beforeFail = Get-FileSha $rec2
  $null = & $pwsh -NoProfile -File (Join-Path $repo 'scripts/leak-scan.ps1') -Range 'nonexistent-ref-0000' -RecordPath $rec2 2>&1; $codeBad = $LASTEXITCODE
  Check 'failed scan exits 1 and preserves prior JSON record byte-for-byte' ($codeBad -eq 1 -and (Get-FileSha $rec2) -eq $beforeFail)

  # Tip-removed-but-in-history stays open on -All rescan.
  $null = & $pwsh -NoProfile -File (Join-Path $repo 'scripts/leak-scan.ps1') -All -RecordPath $rec2 2>&1; $codeAllAgain = $LASTEXITCODE
  $doc2All = [IO.File]::ReadAllText($rec2) | ConvertFrom-Json
  Check 'tip-removed-but-in-history findings stay open on -All rescan' (
    $codeAllAgain -eq 1 -and @($doc2All.findings).Count -eq 2 -and
    @($doc2All.findings | Where-Object { $_.resolution -eq 'open' }).Count -eq 2)

  # 3. Clean -All marks secret findings resolved while preserving deny findings when no deny list ran, then rediscovery reopens.
  $cleanRepo = Join-Path $work 'clean-repo'
  git init -q $cleanRepo
  New-Item -ItemType Directory -Path (Join-Path $cleanRepo 'scripts') | Out-Null
  Copy-Item -LiteralPath (Join-Path $repoRoot 'scripts/leak-scan.ps1') -Destination (Join-Path $cleanRepo 'scripts/leak-scan.ps1')
  Save $cleanRepo 'readme.txt' "clean`n"; git -C $cleanRepo add -A; git -C $cleanRepo commit -q -m clean
  $mixedRec = Join-Path $work 'mixed-findings.json'
  $seeded = [ordered]@{
    schema_version = 1
    updated_at = '2026-12-06T00:00:00Z'
    findings = @($doc1.findings) + @([ordered]@{
      id = 'a' * 64
      category = 'deny'
      commit = $introduced
      place = 'a path'
      rule = 'deny-list entry (in a file name)'
      fingerprint = $null
      occurrences = 1
      resolution = 'open'
    })
  }
  [IO.File]::WriteAllText($mixedRec, ($seeded | ConvertTo-Json -Depth 6) + "`n", [Text.UTF8Encoding]::new($false))
  $null = & $pwsh -NoProfile -File (Join-Path $cleanRepo 'scripts/leak-scan.ps1') -All -RecordPath $mixedRec 2>&1; $codeClean = $LASTEXITCODE
  $docClean = [IO.File]::ReadAllText($mixedRec) | ConvertFrom-Json
  $secResolved = @($docClean.findings | Where-Object { $_.category -eq 'secret' -and $_.resolution -eq 'resolved' }).Count
  $denyStillOpen = @($docClean.findings | Where-Object { $_.category -eq 'deny' -and $_.resolution -eq 'open' }).Count
  Check 'clean -All without deny list marks prior secret findings resolved and preserves prior deny findings open' ($codeClean -eq 0 -and $secResolved -eq 2 -and $denyStillOpen -eq 1)

  # With a deny list present, clean -All resolves the deny finding too.
  Save $cleanRepo '.private/deny-list.txt' "# empty deny list`n"
  $null = & $pwsh -NoProfile -File (Join-Path $cleanRepo 'scripts/leak-scan.ps1') -All -RecordPath $mixedRec 2>&1; $codeCleanDeny = $LASTEXITCODE
  $docCleanDeny = [IO.File]::ReadAllText($mixedRec) | ConvertFrom-Json
  Check 'clean -All with deny list present marks prior deny finding resolved' ($codeCleanDeny -eq 0 -and @($docCleanDeny.findings | Where-Object { $_.category -eq 'deny' -and $_.resolution -eq 'resolved' }).Count -eq 1)

  # Rediscovery reopens resolved secret findings back to open.
  $null = & $pwsh -NoProfile -File (Join-Path $repo 'scripts/leak-scan.ps1') -All -RecordPath $mixedRec 2>&1; $codeReopen = $LASTEXITCODE
  $docReopen = [IO.File]::ReadAllText($mixedRec) | ConvertFrom-Json
  Check 'rediscovery of resolved secret findings reopens them to open with incremented occurrences' (
    $codeReopen -eq 1 -and @($docReopen.findings | Where-Object { $_.category -eq 'secret' -and $_.resolution -eq 'open' -and $_.occurrences -eq 2 }).Count -eq 2)

  # 4. Secret-bearing filename + two distinct deny-listed paths in one commit+rule: distinct stable IDs, zero leaked bytes.
  $sensRepo = Join-Path $work 'sensitive-paths'
  git init -q $sensRepo
  New-Item -ItemType Directory -Path (Join-Path $sensRepo 'scripts') | Out-Null
  Copy-Item -LiteralPath (Join-Path $repoRoot 'scripts/leak-scan.ps1') -Destination (Join-Path $sensRepo 'scripts/leak-scan.ps1')
  Save $sensRepo '.private/deny-list.txt' "$denyWord`n"
  Save $sensRepo "key-$token.txt" "token = $token`n"; git -C $sensRepo add "key-$token.txt"; git -C $sensRepo commit -q -m 'secret path'
  $secretPathCommit = "$(git -C $sensRepo rev-parse HEAD)"
  Save $sensRepo "$denyWord-alpha.txt" "clean alpha`n"
  Save $sensRepo "$denyWord-beta.txt" "clean beta`n"
  git -C $sensRepo add "$denyWord-alpha.txt" "$denyWord-beta.txt"; git -C $sensRepo commit -q -m 'two deny paths'
  $denyPathsCommit = "$(git -C $sensRepo rev-parse HEAD)"

  $sensRec = Join-Path $work 'sensitive-findings.json'
  $sensOut1 = & $pwsh -NoProfile -File (Join-Path $sensRepo 'scripts/leak-scan.ps1') -All -RecordPath $sensRec 2>&1 | Out-String; $codeSens1 = $LASTEXITCODE
  $sensJson1 = [IO.File]::ReadAllText($sensRec)
  $sensOut2 = & $pwsh -NoProfile -File (Join-Path $sensRepo 'scripts/leak-scan.ps1') -All -RecordPath $sensRec 2>&1 | Out-String; $codeSens2 = $LASTEXITCODE
  $sensJson2 = [IO.File]::ReadAllText($sensRec)
  $allText = $sensOut1 + $sensOut2 + $sensJson1 + $sensJson2
  $sensLeaked = $allText.Contains($token) -or $allText.Contains($token.Substring(4, 12)) -or $allText.Contains($denyWord)
  $docSens = $sensJson2 | ConvertFrom-Json
  $secPathFinding = @($docSens.findings | Where-Object { $_.commit -eq $secretPathCommit -and $_.rule -eq 'secret (github-pat)' })
  $denyPathFindings = @($docSens.findings | Where-Object { $_.commit -eq $denyPathsCommit -and $_.category -eq 'deny' })
  Check 'secret-bearing filename and two deny-listed paths leak zero secret/deny bytes across stdout, stderr and JSON' ($codeSens1 -eq 1 -and $codeSens2 -eq 1 -and -not $sensLeaked)
  Check 'secret-bearing filename finding redacts place to a path and fingerprint to null' ($secPathFinding.Count -eq 1 -and $secPathFinding[0].place -eq 'a path' -and $null -eq $secPathFinding[0].fingerprint -and $secPathFinding[0].occurrences -eq 2)
  Check 'two distinct deny-listed paths in one commit+rule produce two distinct stable IDs with redacted place' (
    $denyPathFindings.Count -eq 2 -and $denyPathFindings[0].id -ne $denyPathFindings[1].id -and
    @($denyPathFindings | Where-Object { $_.place -eq 'a path' -and $_.occurrences -eq 2 }).Count -eq 2)

  # 5. Corrupt-read, valid-JSON malformed/duplicate entries, and unwritable-write failures exit 1 leaving prior record intact.
  $corruptRec = Join-Path $work 'corrupt-findings.json'
  [IO.File]::WriteAllText($corruptRec, '{ not valid json', [Text.UTF8Encoding]::new($false)); $corruptSha = Get-FileSha $corruptRec
  $corruptOut = & $pwsh -NoProfile -File (Join-Path $cleanRepo 'scripts/leak-scan.ps1') -All -RecordPath $corruptRec 2>&1 | Out-String; $codeCorrupt = $LASTEXITCODE
  Check 'corrupt existing -RecordPath exits 1 with diagnostic and leaves file untouched' ($codeCorrupt -eq 1 -and $corruptOut -match 'could not be read|invalid|malformed' -and (Get-FileSha $corruptRec) -eq $corruptSha)

  $dupId = 'b' * 64
  $dupRec = Join-Path $work 'dup-findings.json'
  $dupJson = (@{ schema_version = 1; findings = @(
    @{ id = $dupId; category = 'secret'; commit = $introduced; place = 'a.txt:1'; rule = 'r'; fingerprint = $null; occurrences = 1; resolution = 'open' },
    @{ id = $dupId; category = 'secret'; commit = $introduced; place = 'a.txt:1'; rule = 'r'; fingerprint = $null; occurrences = 1; resolution = 'open' }
  ) } | ConvertTo-Json -Depth 6)
  [IO.File]::WriteAllText($dupRec, $dupJson, [Text.UTF8Encoding]::new($false)); $dupSha = Get-FileSha $dupRec
  $dupOut = & $pwsh -NoProfile -File (Join-Path $cleanRepo 'scripts/leak-scan.ps1') -All -RecordPath $dupRec 2>&1 | Out-String; $codeDup = $LASTEXITCODE
  Check 'valid JSON with duplicate IDs exits 1 and preserves file byte-for-byte' ($codeDup -eq 1 -and $dupOut -match 'malformed or duplicate' -and (Get-FileSha $dupRec) -eq $dupSha)

  $badSchemaRec = Join-Path $work 'bad-schema-findings.json'
  $badSchemaJson = (@{ schema_version = 1; findings = @(
    @{ id = 'not-a-sha256'; category = 'secret'; occurrences = 1; resolution = 'weird' }
  ) } | ConvertTo-Json -Depth 6)
  [IO.File]::WriteAllText($badSchemaRec, $badSchemaJson, [Text.UTF8Encoding]::new($false)); $badSchemaSha = Get-FileSha $badSchemaRec
  $badSchemaOut = & $pwsh -NoProfile -File (Join-Path $cleanRepo 'scripts/leak-scan.ps1') -All -RecordPath $badSchemaRec 2>&1 | Out-String; $codeBadSchema = $LASTEXITCODE
  Check 'valid JSON with malformed entry schema exits 1 and preserves file byte-for-byte' ($codeBadSchema -eq 1 -and $badSchemaOut -match 'malformed or duplicate' -and (Get-FileSha $badSchemaRec) -eq $badSchemaSha)

  $noFpRec = Join-Path $work 'missing-fp-findings.json'
  $noFpJson = (@{ schema_version = 1; findings = @(
    @{ id = ('d' * 64); category = 'secret'; commit = $introduced; place = 'a.txt:1'; rule = 'secret (github-pat)'; occurrences = 1; resolution = 'open' }
  ) } | ConvertTo-Json -Depth 6)
  [IO.File]::WriteAllText($noFpRec, $noFpJson, [Text.UTF8Encoding]::new($false)); $noFpSha = Get-FileSha $noFpRec
  $noFpOut = & $pwsh -NoProfile -File (Join-Path $cleanRepo 'scripts/leak-scan.ps1') -All -RecordPath $noFpRec 2>&1 | Out-String; $codeNoFp = $LASTEXITCODE
  Check 'valid JSON omitting only the fingerprint key exits 1 and preserves file byte-for-byte' ($codeNoFp -eq 1 -and $noFpOut -match 'malformed or duplicate' -and (Get-FileSha $noFpRec) -eq $noFpSha)

  $badCatRec = Join-Path $work 'bad-cat-findings.json'
  $badCatJson = (@{ schema_version = 1; findings = @(
    @{ id = ('e' * 64); category = 'machine-path'; commit = $introduced; place = 'a.txt:1'; rule = 'machine path'; fingerprint = $null; occurrences = 1; resolution = 'open' }
  ) } | ConvertTo-Json -Depth 6)
  [IO.File]::WriteAllText($badCatRec, $badCatJson, [Text.UTF8Encoding]::new($false))
  $badCatHashBefore = (Get-FileHash -LiteralPath $badCatRec -Algorithm SHA256).Hash
  $badCatOut = & $pwsh -NoProfile -File (Join-Path $cleanRepo 'scripts/leak-scan.ps1') -All -RecordPath $badCatRec 2>&1 | Out-String; $codeBadCat = $LASTEXITCODE
  $badCatHashAfter = (Get-FileHash -LiteralPath $badCatRec -Algorithm SHA256).Hash
  Check 'unsupported category (machine-path) exits 1 and preserves file SHA-256' ($codeBadCat -eq 1 -and $badCatOut -match 'malformed or duplicate' -and $badCatHashBefore -eq $badCatHashAfter)

  # Two deny lines in one file + two secret-bearing refs pointing at the same SHA retain distinct stable IDs across two scans.
  $multiRepo = Join-Path $work 'multi-distinct'
  git init -q $multiRepo
  New-Item -ItemType Directory -Path (Join-Path $multiRepo 'scripts') | Out-Null
  Copy-Item -LiteralPath (Join-Path $repoRoot 'scripts/leak-scan.ps1') -Destination (Join-Path $multiRepo 'scripts/leak-scan.ps1')
  Save $multiRepo '.private/deny-list.txt' "$denyWord`n"
  Save $multiRepo 'two-lines.txt' "line1 $denyWord`nline2 $denyWord`n"
  git -C $multiRepo add 'two-lines.txt'; git -C $multiRepo commit -q -m 'two deny lines'
  $multiSha = "$(git -C $multiRepo rev-parse HEAD)"
  git -C $multiRepo branch "ref-a-$token" $multiSha
  git -C $multiRepo branch "ref-b-$token" $multiSha
  $multiRec = Join-Path $work 'multi-distinct.json'
  $null = & $pwsh -NoProfile -File (Join-Path $multiRepo 'scripts/leak-scan.ps1') -All -RecordPath $multiRec 2>&1; $codeM1 = $LASTEXITCODE
  $null = & $pwsh -NoProfile -File (Join-Path $multiRepo 'scripts/leak-scan.ps1') -All -RecordPath $multiRec 2>&1; $codeM2 = $LASTEXITCODE
  $multiRaw = [IO.File]::ReadAllText($multiRec)
  $multiDoc = $multiRaw | ConvertFrom-Json
  $denyLineFindings = @($multiDoc.findings | Where-Object { $_.category -eq 'deny' -and $_.rule -eq 'deny-list entry' })
  $secretRefFindings = @($multiDoc.findings | Where-Object { $_.category -eq 'secret' -and $_.rule -match 'in its name' })
  Check 'two deny lines in one file produce two distinct stable records with occurrences = 2' (
    $codeM1 -eq 1 -and $codeM2 -eq 1 -and -not $multiRaw.Contains($denyWord) -and
    $denyLineFindings.Count -eq 2 -and $denyLineFindings[0].id -ne $denyLineFindings[1].id -and
    @($denyLineFindings | Where-Object { $_.occurrences -eq 2 }).Count -eq 2)
  Check 'two secret-bearing refs at the same SHA produce two distinct stable redacted records with occurrences = 2' (
    -not $multiRaw.Contains($token) -and -not $multiRaw.Contains($token.Substring(4, 12)) -and
    $secretRefFindings.Count -eq 2 -and $secretRefFindings[0].id -ne $secretRefFindings[1].id -and
    @($secretRefFindings | Where-Object { $_.occurrences -eq 2 }).Count -eq 2)

  # Carried-forward unseen finding whose place/fingerprint becomes sensitive under current deny list is redacted on merge.
  $carryRec = Join-Path $work 'carry-redact.json'
  $carrySeed = [ordered]@{
    schema_version = 1
    updated_at = '2026-12-06T00:00:00Z'
    findings = @([ordered]@{
      id = 'c' * 64
      category = 'secret'
      commit = $introduced
      place = "$denyWord/old.txt:1"
      rule = 'secret (github-pat)'
      fingerprint = "${introduced}:$denyWord/old.txt:github-pat:1"
      occurrences = 1
      resolution = 'open'
    })
  }
  [IO.File]::WriteAllText($carryRec, ($carrySeed | ConvertTo-Json -Depth 6) + "`n", [Text.UTF8Encoding]::new($false))
  Save $cleanRepo '.private/deny-list.txt' "$denyWord`n"
  $null = & $pwsh -NoProfile -File (Join-Path $cleanRepo 'scripts/leak-scan.ps1') -All -RecordPath $carryRec 2>&1; $codeCarry = $LASTEXITCODE
  $carryText = [IO.File]::ReadAllText($carryRec)
  $carryDoc = $carryText | ConvertFrom-Json
  Check 'carried-forward unseen finding whose path becomes sensitive is redacted on merge with zero deny bytes' (
    $codeCarry -eq 0 -and -not $carryText.Contains($denyWord) -and
    $carryDoc.findings[0].place -eq 'a path' -and $null -eq $carryDoc.findings[0].fingerprint -and $carryDoc.findings[0].resolution -eq 'resolved')

  # Push followed by -All for the same denied ref name deduplicates to one ID (occurrences = 2).
  $refBare = Join-Path $work 'ref-bare.git'
  git init -q --bare $refBare
  $refRepo = Join-Path $work 'ref-repo'
  git init -q $refRepo
  New-Item -ItemType Directory -Path (Join-Path $refRepo 'scripts/lib') | Out-Null
  Copy-Item -LiteralPath (Join-Path $repoRoot 'scripts/leak-scan.ps1') -Destination (Join-Path $refRepo 'scripts/leak-scan.ps1')
  Copy-Item -LiteralPath (Join-Path $repoRoot 'scripts/machine-path-check.ps1') -Destination (Join-Path $refRepo 'scripts/machine-path-check.ps1')
  Copy-Item -LiteralPath (Join-Path $repoRoot 'scripts/lib/overlay.ps1') -Destination (Join-Path $refRepo 'scripts/lib/overlay.ps1')
  Save $refRepo '.private/deny-list.txt' "$denyWord`n"
  Save $refRepo 'ok.txt' "clean`n"; git -C $refRepo add 'ok.txt'; git -C $refRepo commit -q -m 'ok'
  $refHead = "$(git -C $refRepo rev-parse HEAD)"
  git -C $refRepo branch "$denyWord-branch" $refHead
  git -C $refRepo remote add origin $refBare
  $refRec = Join-Path $work 'ref-dedup.json'
  $zeroSha = '0' * 40
  $null = & $pwsh -NoProfile -File (Join-Path $refRepo 'scripts/leak-scan.ps1') -Remote origin -Updates @("refs/heads/$denyWord-branch $refHead refs/heads/$denyWord-branch $zeroSha") -RecordPath $refRec 2>&1; $codeRefPush = $LASTEXITCODE
  $null = & $pwsh -NoProfile -File (Join-Path $refRepo 'scripts/leak-scan.ps1') -All -RecordPath $refRec 2>&1; $codeRefAll = $LASTEXITCODE
  $refDoc = [IO.File]::ReadAllText($refRec) | ConvertFrom-Json
  $refFindings = @($refDoc.findings | Where-Object { $_.category -eq 'deny' -and $_.rule -eq 'deny-list entry (in its name)' })
  Check 'denied ref scanned by push then -All produces one canonical ID with occurrences = 2' ($codeRefPush -eq 1 -and $codeRefAll -eq 1 -and $refFindings.Count -eq 1 -and $refFindings[0].occurrences -eq 2)

  # The same, for a ref name holding a byte that is not UTF-8 (0xFF), as a Linux push can carry: the push record goes in
  # as git's own raw bytes on standard input, and -All must hash the identical bytes. A decode-then-re-encode of the name
  # (the round 2 bug) turns 0xFF into EF BF BD, so the two scans would give two IDs.
  [byte[]]$rawRefName = [Text.Encoding]::ASCII.GetBytes("refs/heads/$denyWord-") + [byte[]](0xFF) + [Text.Encoding]::ASCII.GetBytes('-branch')
  $packed = [Collections.Generic.List[byte]]::new()
  $packed.AddRange([Text.Encoding]::ASCII.GetBytes("# pack-refs with: peeled fully-peeled sorted `n$refHead "))
  $packed.AddRange($rawRefName); $packed.Add(10)
  [IO.File]::WriteAllBytes((Join-Path $refRepo '.git/packed-refs'), $packed.ToArray())
  git -C $refRepo branch -q -D "$denyWord-branch"
  $listedRaw = $false
  $probe = [Diagnostics.ProcessStartInfo]::new('git')
  foreach ($a in '-C', $refRepo, 'for-each-ref', '--format=%(refname)') { $probe.ArgumentList.Add($a) }
  $probe.RedirectStandardOutput = $true; $probe.UseShellExecute = $false
  $probeProc = [Diagnostics.Process]::Start($probe); $probeOut = [IO.MemoryStream]::new(); $probeProc.StandardOutput.BaseStream.CopyTo($probeOut); $probeProc.WaitForExit()
  $listedRaw = [Convert]::ToHexString($probeOut.ToArray()).Contains([Convert]::ToHexString($rawRefName))
  Check 'the fixture ref name reaches git as raw bytes, 0xFF intact' $listedRaw
  $rawRec = Join-Path $work 'raw-ref-dedup.json'
  $pushLine = [Collections.Generic.List[byte]]::new()
  $pushLine.AddRange($rawRefName); $pushLine.AddRange([Text.Encoding]::ASCII.GetBytes(" $refHead ")); $pushLine.AddRange($rawRefName); $pushLine.AddRange([Text.Encoding]::ASCII.GetBytes(" $zeroSha`n"))
  $scan = [Diagnostics.ProcessStartInfo]::new($pwsh)
  foreach ($a in '-NoProfile', '-File', (Join-Path $refRepo 'scripts/leak-scan.ps1'), '-Remote', 'origin', '-RecordPath', $rawRec) { $scan.ArgumentList.Add($a) }
  $scan.RedirectStandardInput = $true; $scan.RedirectStandardOutput = $true; $scan.RedirectStandardError = $true; $scan.UseShellExecute = $false
  $scanProc = [Diagnostics.Process]::Start($scan)
  $scanOutTask = $scanProc.StandardOutput.ReadToEndAsync(); $scanErrTask = $scanProc.StandardError.ReadToEndAsync()
  $lineBytes = $pushLine.ToArray(); $scanProc.StandardInput.BaseStream.Write($lineBytes, 0, $lineBytes.Length); $scanProc.StandardInput.Close()
  if (-not $scanProc.WaitForExit(300000)) { $scanProc.Kill($true); throw 'the raw-stdin push scan did not finish in 5 minutes' }
  $null = $scanOutTask.Result, $scanErrTask.Result
  $codeRawPush = $scanProc.ExitCode
  $null = & $pwsh -NoProfile -File (Join-Path $refRepo 'scripts/leak-scan.ps1') -All -RecordPath $rawRec 2>&1; $codeRawAll = $LASTEXITCODE
  $rawDoc = [IO.File]::ReadAllText($rawRec) | ConvertFrom-Json
  $rawFindings = @($rawDoc.findings | Where-Object { $_.category -eq 'deny' -and $_.rule -eq 'deny-list entry (in its name)' })
  Check 'a non-UTF-8 denied ref pushed through raw stdin then scanned by -All keeps one ID with occurrences = 2' ($codeRawPush -eq 1 -and $codeRawAll -eq 1 -and $rawFindings.Count -eq 1 -and $rawFindings[0].occurrences -eq 2) "(push exit $codeRawPush, -All exit $codeRawAll, $($rawFindings.Count) finding(s))"

  $dirTarget = Join-Path $work 'record-is-dir'
  New-Item -ItemType Directory -Force -Path $dirTarget | Out-Null
  $dirOut = & $pwsh -NoProfile -File (Join-Path $cleanRepo 'scripts/leak-scan.ps1') -All -RecordPath $dirTarget 2>&1 | Out-String; $codeDir = $LASTEXITCODE
  Check 'directory as -RecordPath exits 1 with diagnostic' ($codeDir -eq 1 -and $dirOut -match 'directory')

  $fileAsParent = Join-Path $work 'not-a-dir'
  [IO.File]::WriteAllText($fileAsParent, 'blocker', [Text.UTF8Encoding]::new($false))
  $unwritablePath = Join-Path $fileAsParent 'findings.json'
  $writeOut = & $pwsh -NoProfile -File (Join-Path $cleanRepo 'scripts/leak-scan.ps1') -All -RecordPath $unwritablePath 2>&1 | Out-String; $codeWrite = $LASTEXITCODE
  $leftoverTmp = @(Get-ChildItem -LiteralPath $work -Filter '*.tmp' -ErrorAction Ignore)
  Check 'unwritable -RecordPath exits 1 with diagnostic and leaves no .tmp files behind' ($codeWrite -eq 1 -and $writeOut -match 'could not be written' -and $leftoverTmp.Count -eq 0)

  # 6. plan.yml wiring: schedule, SHA-256 pin, matching -RecordPath + upload-artifact path, if: always(), PR artifact separation.
  $wf = [IO.File]::ReadAllText((Join-Path $repoRoot '.github/workflows/plan.yml'))
  Check 'plan.yml defines a weekly schedule cron trigger' ($wf -match "(?m)^\s+schedule:\s*\r?\n(?:\s+#.*\r?\n)*\s+-\s+cron:\s*'0 4 \* \* 1'")
  Check 'plan.yml installs gitleaks 8.30.1 with strict SHA-256 verification' ($wf -match 'v8\.30\.1/gitleaks_8\.30\.1_linux_x64\.tar\.gz' -and $wf -match 'sha256sum --check --strict')
  Check 'plan.yml passes matching -RecordPath and upload-artifact path with if: always(), checks restore member, and separates PR artifact name' (
    $wf -match 'leak-scan\.ps1 -All -RecordPath "\$work"' -and
    $wf -match 'if \[ ! -f "\$RUNNER_TEMP/prev-findings/secret-findings\.json" \]' -and
    $wf -match 'before_inode=' -and
    $wf -match 'mv "\$work" "\$out"' -and
    $wf -match 'if: always\(\)' -and
    $wf -match 'actions/upload-artifact@v4' -and
    $wf -match 'secret-history-findings-pr' -and
    $wf -match 'secret-history-findings' -and
    $wf -match 'path:\s*\$\{\{\s*runner\.temp\s*\}\}/secret-findings\.json')
  Check 'plan.yml restores prior findings only from trusted main workflow runs of the base repository with pagination' (
    $wf -match "github\.event_name != 'pull_request' && github\.ref == 'refs/heads/main'" -and
    $wf -match 'gh api --paginate "repos/\$repo/actions/workflows/plan\.yml/runs\?branch=main&status=completed&per_page=100"' -and
    $wf -match 'head_repository\.full_name')
  Check 'plan.yml invokes scripts/check-gitleaks-pin.ps1 on schedule or workflow_dispatch' ($wf -match "scripts/check-gitleaks-pin\.ps1 -PinnedVersion 8\.30\.1")

  # 7. scripts/check-gitleaks-pin.ps1 against newer upstream, adopted 8.30.1, and unavailable upstream.
  function ConvertTo-FileUri([string]$filePath) {
    $norm = [IO.Path]::GetFullPath($filePath).Replace('\', '/')
    if ($norm.StartsWith('/')) { "file://$norm" } else { "file:///$norm" }
  }
  $pinScript = Join-Path $repoRoot 'scripts/check-gitleaks-pin.ps1'
  $newerJson = Join-Path $work 'release-newer.json'
  [IO.File]::WriteAllText($newerJson, '{"tag_name":"v8.31.0"}', [Text.UTF8Encoding]::new($false))
  $outNewer = & $pwsh -NoProfile -File $pinScript -PinnedVersion '8.30.1' -ReleaseUrl (ConvertTo-FileUri $newerJson) 2>&1 | Out-String; $codeNewer = $LASTEXITCODE
  Check 'check-gitleaks-pin logs advisory notice naming pinned and newer version' ($codeNewer -eq 0 -and $outNewer -match 'notice:' -and $outNewer -match '8\.31\.0' -and $outNewer -match '8\.30\.1') "($outNewer)"

  $sameJson = Join-Path $work 'release-same.json'
  [IO.File]::WriteAllText($sameJson, '{"tag_name":"v8.30.1"}', [Text.UTF8Encoding]::new($false))
  $outSame = & $pwsh -NoProfile -File $pinScript -PinnedVersion '8.30.1' -ReleaseUrl (ConvertTo-FileUri $sameJson) 2>&1 | Out-String; $codeSame = $LASTEXITCODE
  Check 'check-gitleaks-pin reports up-to-date for adopted 8.30.1 with no upgrade notice' ($codeSame -eq 0 -and $outSame -match 'up-to-date' -and $outSame -notmatch 'notice: newer') "($outSame)"

  $olderJson = Join-Path $work 'release-older.json'
  [IO.File]::WriteAllText($olderJson, '{"tag_name":"v8.29.0"}', [Text.UTF8Encoding]::new($false))
  $outOlder = & $pwsh -NoProfile -File $pinScript -PinnedVersion '8.30.1' -ReleaseUrl (ConvertTo-FileUri $olderJson) 2>&1 | Out-String; $codeOlder = $LASTEXITCODE
  Check 'check-gitleaks-pin reports ahead-of-upstream advisory when upstream is below pin' ($codeOlder -eq 0 -and $outOlder -match 'ahead of upstream' -and $outOlder -match '8\.30\.1' -and $outOlder -match '8\.29\.0' -and $outOlder -notmatch 'up-to-date') "($outOlder)"

  $outUnavail = & $pwsh -NoProfile -File $pinScript -PinnedVersion '8.30.1' -ReleaseUrl 'http://127.0.0.1:1/unreachable' -TimeoutSeconds 2 2>&1 | Out-String; $codeUnavail = $LASTEXITCODE
  Check 'check-gitleaks-pin logs warning and exits 0 when upstream is unavailable' ($codeUnavail -eq 0 -and $outUnavail -match 'warning:' -and $outUnavail -match '8\.30\.1')
  $pinSrc = [IO.File]::ReadAllText($pinScript)
  Check 'check-gitleaks-pin restricts GH_TOKEN authorization header to https://api.github.com' ($pinSrc -match "uri\.Scheme -ieq 'https' -and \`$uri\.Host -ieq 'api\.github\.com'")
} finally {
  foreach ($name in $changed) { if ($null -eq $saved[$name]) { Remove-Item -LiteralPath "Env:$name" -ErrorAction Ignore } else { Set-Item -LiteralPath "Env:$name" -Value $saved[$name] } }
  Remove-Item -LiteralPath $work -Recurse -Force
}
if ($failed) { "$failed check(s) failed"; exit 1 }
'all checks passed'
