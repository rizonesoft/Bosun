# Tests CONTRIBUTING.md's documented .NET test command and tests/dotnet_nodes_test.ps1 live progress reporting
# (D00 T07 §9): verifies the documented command matches real [queued] steps in scripts/check-all.ps1 -List and
# the SDK version in global.json, and verifies live elapsed-time progress without printing build.log on progress
# or on build failure.
$ErrorActionPreference = 'Stop'
$repo = Split-Path $PSScriptRoot
. (Join-Path $repo 'scripts/lib/scratch.ps1')
$work = New-BosunScratchFolder -Name 'dotnet-nodes-progress-test'
$failed = 0

function Check([string]$name, [bool]$ok, [string]$detail = '') {
  if ($ok) { "ok   $name" } else { "FAIL $name $detail"; $script:failed++ }
}

if (-not ('BosunNodesLineCapture' -as [type])) {
  Add-Type -TypeDefinition @'
using System;
using System.Collections.Concurrent;
using System.Diagnostics;

public sealed class BosunNodesLineEvent {
  public DateTimeOffset TimestampUtc;
  public string Text;
}

public sealed class BosunNodesLineCapture {
  private readonly ConcurrentQueue<BosunNodesLineEvent> _stdout = new ConcurrentQueue<BosunNodesLineEvent>();
  private readonly ConcurrentQueue<BosunNodesLineEvent> _stderr = new ConcurrentQueue<BosunNodesLineEvent>();

  public void Attach(Process proc) {
    proc.OutputDataReceived += (s, e) => {
      if (e.Data != null) {
        _stdout.Enqueue(new BosunNodesLineEvent { TimestampUtc = DateTimeOffset.UtcNow, Text = e.Data });
      }
    };
    proc.ErrorDataReceived += (s, e) => {
      if (e.Data != null) {
        _stderr.Enqueue(new BosunNodesLineEvent { TimestampUtc = DateTimeOffset.UtcNow, Text = e.Data });
      }
    };
    proc.BeginOutputReadLine();
    proc.BeginErrorReadLine();
  }

  public BosunNodesLineEvent[] GetStdout() { return _stdout.ToArray(); }
  public BosunNodesLineEvent[] GetStderr() { return _stderr.ToArray(); }
}
'@
}

function Stop-ProcessTree([int]$procId) {
  if ($procId -le 0) { return }
  $psi = [Diagnostics.ProcessStartInfo]::new((Join-Path $env:SystemRoot 'System32\taskkill.exe'))
  $psi.UseShellExecute = $false
  $psi.CreateNoWindow = $true
  $psi.RedirectStandardOutput = $true
  $psi.RedirectStandardError = $true
  foreach ($a in '/F', '/T', '/PID', "$procId") { $psi.ArgumentList.Add($a) }
  $tk = [Diagnostics.Process]::Start($psi)
  if ($tk) { [void]$tk.WaitForExit(10000); $tk.Dispose() }
}

function Invoke-NodesHarness([string[]]$extraArgs, [hashtable]$extraEnv, [int]$timeoutMs) {
  $psi = [Diagnostics.ProcessStartInfo]::new((Join-Path $PSHOME 'pwsh.exe'))
  $psi.WorkingDirectory = $repo
  $psi.UseShellExecute = $false
  $psi.CreateNoWindow = $true
  $psi.RedirectStandardOutput = $true
  $psi.RedirectStandardError = $true
  foreach ($a in '-NoProfile', '-File', (Join-Path $repo 'tests/dotnet_nodes_test.ps1')) {
    $psi.ArgumentList.Add($a)
  }
  foreach ($a in $extraArgs) { $psi.ArgumentList.Add($a) }
  foreach ($k in $extraEnv.Keys) { $psi.Environment[$k] = [string]$extraEnv[$k] }

  $proc = [Diagnostics.Process]::new()
  $proc.StartInfo = $psi
  $capture = [BosunNodesLineCapture]::new()
  $started = $false
  try {
    $started = $proc.Start()
    $capture.Attach($proc)
    $deadline = [DateTimeOffset]::UtcNow.AddMilliseconds($timeoutMs)
    $exited = $false
    while ([DateTimeOffset]::UtcNow -lt $deadline) {
      if ($proc.WaitForExit(200)) {
        $exited = $true
        break
      }
    }
    if ($exited) {
      $proc.WaitForExit()
      $code = $proc.ExitCode
    } else {
      Stop-ProcessTree $proc.Id
      $code = -1
    }
    [pscustomobject]@{
      Exited = $exited
      ExitCode = $code
      Stdout = $capture.GetStdout()
      Stderr = $capture.GetStderr()
    }
  } finally {
    if ($started -and -not $proc.HasExited) { Stop-ProcessTree $proc.Id }
    $proc.Dispose()
  }
}

try {
  # --- Step 1: CONTRIBUTING.md documented .NET test command matches global.json and check-all.ps1 -List ---
  $globalJson = Get-Content -LiteralPath (Join-Path $repo 'global.json') -Raw | ConvertFrom-Json
  $sdkVersion = [string]$globalJson.sdk.version
  $contrib = Get-Content -LiteralPath (Join-Path $repo 'CONTRIBUTING.md') -Raw

  $cmdMatch = [regex]::Match($contrib, '(?m)^pwsh scripts/check-all\.ps1 -Only ([A-Za-z0-9_,-]+)\r?$')
  Check 'CONTRIBUTING.md documents one queued check-all.ps1 -Only command' $cmdMatch.Success
  $docSteps = if ($cmdMatch.Success) { @($cmdMatch.Groups[1].Value -split ',') } else { @() }
  $hasRequiredSteps = ('build' -in $docSteps) -and ('dotnet-build' -in $docSteps) -and ('dotnet-tests' -in $docSteps)
  Check 'documented command includes build, dotnet-build, and dotnet-tests' $hasRequiredSteps "($($docSteps -join ','))"

  $listOut = @(& (Join-Path $PSHOME 'pwsh.exe') -NoProfile -File (Join-Path $repo 'scripts/check-all.ps1') -List 2>&1)
  $listCode = $LASTEXITCODE
  $queuedSteps = @{}
  foreach ($line in $listOut) {
    if ([string]$line -match '^([A-Za-z0-9_:-]+): \[queued\] ') {
      $queuedSteps[$Matches[1]] = $true
    }
  }
  $allQueued = ($listCode -eq 0) -and ($docSteps.Count -gt 0) -and (@($docSteps | Where-Object { -not $queuedSteps.ContainsKey($_) }).Count -eq 0)
  Check 'every step in the documented command exists and is [queued] in check-all.ps1 -List' $allQueued "(exit $listCode, steps $($docSteps -join ','))"

  $needsSection = [regex]::Match($contrib, '(?s)## What do I need\?(.*?)## Which checks must pass\?').Groups[1].Value
  $checksSection = [regex]::Match($contrib, '(?s)## Which checks must pass\?(.*?)## ').Groups[1].Value
  $sdkToken = '(?<![0-9A-Za-z._-])' + [regex]::Escape($sdkVersion) + '(?![0-9A-Za-z._-])'
  Check 'CONTRIBUTING.md names the global.json SDK version in What do I need' ($needsSection -match $sdkToken -and $needsSection -match 'global\.json') "(sdk $sdkVersion)"
  Check 'CONTRIBUTING.md names the global.json SDK version beside the .NET test command' ($checksSection -match $sdkToken -and $checksSection -match 'global\.json') "(sdk $sdkVersion)"

  # --- Step 2: fake dotnet harness for live progress and build.log non-disclosure ---
  $fakeBin = Join-Path $work 'fake-bin'
  $childScratch = Join-Path $work 'child-scratch'
  New-Item -ItemType Directory -Force -Path $fakeBin, $childScratch | Out-Null

  Set-Content -LiteralPath (Join-Path $fakeBin 'fake-dotnet.ps1') -Value @'
$ErrorActionPreference = 'Stop'
$isWithRsp = Test-Path -LiteralPath (Join-Path (Get-Location) 'Directory.Build.rsp')
$sentinel = $env:BOSUN_FAKE_DOTNET_SENTINEL
if ($sentinel) {
  [Console]::Out.WriteLine($sentinel)
  [Console]::Out.Flush()
  [Console]::Error.WriteLine("$sentinel-ERR")
  [Console]::Error.Flush()
}
if ($isWithRsp) {
  if ($env:BOSUN_FAKE_DOTNET_START_FILE) {
    Set-Content -LiteralPath $env:BOSUN_FAKE_DOTNET_START_FILE -Value ([DateTimeOffset]::UtcNow.ToString('O'))
  }
  $sleepMs = [int]($env:BOSUN_FAKE_DOTNET_SLEEP_MS ?? '0')
  if ($sleepMs -gt 0) { Start-Sleep -Milliseconds $sleepMs }
  if ($env:BOSUN_FAKE_DOTNET_DONE_FILE) {
    Set-Content -LiteralPath $env:BOSUN_FAKE_DOTNET_DONE_FILE -Value ([DateTimeOffset]::UtcNow.ToString('O'))
  }
}
$code = [int]($env:BOSUN_FAKE_DOTNET_EXIT ?? '0')
exit $code
'@
  Set-Content -LiteralPath (Join-Path $fakeBin 'dotnet.cmd') -Value "@echo off`r`n`"$PSHOME\pwsh.exe`" -NoProfile -File `"%~dp0fake-dotnet.ps1`" %*`r`nexit /b %ERRORLEVEL%"

  $pathWithFake = "$fakeBin;$env:PATH"

  # 2a. Multi-interval live progress with -ProgressSeconds 1 (fast deterministic spacing & case name check).
  $done1 = Join-Path $work 'done-1s.txt'
  $sentinel1 = 'SENTINEL_BUILD_LOG_1S_SECRET'
  $res1 = Invoke-NodesHarness @('-ProgressSeconds', '1') @{
    PATH = $pathWithFake
    BOSUN_SCRATCH = $childScratch
    BOSUN_FAKE_DOTNET_SLEEP_MS = '3600'
    BOSUN_FAKE_DOTNET_DONE_FILE = $done1
    BOSUN_FAKE_DOTNET_SENTINEL = $sentinel1
    BOSUN_FAKE_DOTNET_EXIT = '0'
  } 60000

  $tDone1 = [DateTimeOffset]::Parse((Get-Content -LiteralPath $done1 -Raw).Trim())
  $prog1 = @($res1.Stdout | Where-Object { $_.Text -match '^\s*building with Directory\.Build\.rsp:\s+(\d+)\s+s elapsed$' })
  $liveBeforeDone1 = @($prog1 | Where-Object { $_.TimestampUtc -lt $tDone1 })
  $vals1 = @($prog1 | ForEach-Object { if ($_.Text -match '(\d+)\s+s elapsed$') { [int]$Matches[1] } })
  $strictlyIncreasing1 = ($vals1.Count -ge 3)
  for ($i = 1; $i -lt $vals1.Count; $i++) {
    if ($vals1[$i] -le $vals1[$i - 1]) { $strictlyIncreasing1 = $false }
  }
  $spacingOk1 = ($prog1.Count -ge 3)
  for ($i = 1; $i -lt $prog1.Count; $i++) {
    $gap = ($prog1[$i].TimestampUtc - $prog1[$i - 1].TimestampUtc).TotalSeconds
    if ($gap -lt 0.5 -or $gap -gt 2.5) { $spacingOk1 = $false }
  }
  $allOut1 = (($res1.Stdout | ForEach-Object { $_.Text }) + ($res1.Stderr | ForEach-Object { $_.Text })) -join "`n"
  Check '-ProgressSeconds 1 emits at least 3 live progress lines before build exit naming the active case' ($res1.Exited -and $liveBeforeDone1.Count -ge 3) "(exited=$($res1.Exited), total=$($prog1.Count), live=$($liveBeforeDone1.Count))"
  Check '-ProgressSeconds 1 elapsed values strictly increase with ~1 s spacing' ($strictlyIncreasing1 -and $spacingOk1) "(vals=$($vals1 -join ','))"
  Check '-ProgressSeconds 1 never leaks build.log sentinel to stdout or stderr' (-not $allOut1.Contains($sentinel1))

  # 2b. Default 30-second interval: zero lines before 28 s, first line near 30 s (28..35 s) before build exit.
  $start30 = Join-Path $work 'start-30s.txt'
  $done30 = Join-Path $work 'done-30s.txt'
  $sentinel30 = 'SENTINEL_BUILD_LOG_30S_SECRET'
  $res30 = Invoke-NodesHarness @() @{
    PATH = $pathWithFake
    BOSUN_SCRATCH = $childScratch
    BOSUN_FAKE_DOTNET_SLEEP_MS = '32000'
    BOSUN_FAKE_DOTNET_START_FILE = $start30
    BOSUN_FAKE_DOTNET_DONE_FILE = $done30
    BOSUN_FAKE_DOTNET_SENTINEL = $sentinel30
    BOSUN_FAKE_DOTNET_EXIT = '0'
  } 90000

  $caseLine30 = $res30.Stdout | Where-Object { $_.Text -eq 'case: with Directory.Build.rsp' } | Select-Object -First 1
  $tFakeStart30 = [DateTimeOffset]::Parse((Get-Content -LiteralPath $start30 -Raw).Trim())
  $tDone30 = [DateTimeOffset]::Parse((Get-Content -LiteralPath $done30 -Raw).Trim())
  $prog30 = @($res30.Stdout | Where-Object { $_.Text -match '^\s*building with Directory\.Build\.rsp:\s+(\d+)\s+s elapsed$' })
  $firstDeltaFake30 = if ($prog30.Count -gt 0) { ($prog30[0].TimestampUtc - $tFakeStart30).TotalSeconds } else { -1 }
  $firstDeltaCase30 = if ($prog30.Count -gt 0 -and $caseLine30) { ($prog30[0].TimestampUtc - $caseLine30.TimestampUtc).TotalSeconds } else { -1 }
  $firstElapsed30 = if ($prog30.Count -gt 0 -and $prog30[0].Text -match '(\d+)\s+s elapsed$') { [int]$Matches[1] } else { -1 }
  $earlyFake30 = @($prog30 | Where-Object { ($_.TimestampUtc - $tFakeStart30).TotalSeconds -lt 25.0 })
  $earlyCase30 = if ($caseLine30) { @($prog30 | Where-Object { ($_.TimestampUtc - $caseLine30.TimestampUtc).TotalSeconds -lt 28.0 }) } else { @() }
  $live30 = @($prog30 | Where-Object { $_.TimestampUtc -lt $tDone30 })
  $allOut30 = (($res30.Stdout | ForEach-Object { $_.Text }) + ($res30.Stderr | ForEach-Object { $_.Text })) -join "`n"
  Check 'default 30-second interval emits zero early progress lines' ($res30.Exited -and $null -ne $caseLine30 -and $earlyFake30.Count -eq 0 -and $earlyCase30.Count -eq 0) "(earlyFake=$($earlyFake30.Count), earlyCase=$($earlyCase30.Count), deltaFake=$([math]::Round($firstDeltaFake30, 2))s, deltaCase=$([math]::Round($firstDeltaCase30, 2))s)"
  Check 'default 30-second interval emits live progress near 30 s from build start before exit' ($live30.Count -ge 1 -and $firstDeltaFake30 -ge 25.0 -and $firstDeltaFake30 -le 35.0 -and $firstDeltaCase30 -ge 28.0 -and $firstDeltaCase30 -le 35.0 -and $firstElapsed30 -ge 30) "(live=$($live30.Count), deltaFake=$([math]::Round($firstDeltaFake30, 2))s, deltaCase=$([math]::Round($firstDeltaCase30, 2))s, reported=$firstElapsed30)"
  Check 'default 30-second run never leaks build.log sentinel to stdout or stderr' (-not $allOut30.Contains($sentinel30))

  # 2c. Nonzero-exit build failure: exits nonzero, names case/exit/log path, retains sentinel in build.log, omits it from stdout/stderr.
  $sentinelFail = 'SENTINEL_BUILD_FAILURE_SECRET_LINE'
  $resFail = Invoke-NodesHarness @() @{
    PATH = $pathWithFake
    BOSUN_SCRATCH = $childScratch
    BOSUN_FAKE_DOTNET_SLEEP_MS = '0'
    BOSUN_FAKE_DOTNET_SENTINEL = $sentinelFail
    BOSUN_FAKE_DOTNET_EXIT = '7'
  } 60000

  $stdoutFail = ($resFail.Stdout | ForEach-Object { $_.Text }) -join "`n"
  $stderrFail = ($resFail.Stderr | ForEach-Object { $_.Text }) -join "`n"
  $logMatch = [regex]::Match($stdoutFail, '(?m)case: with Directory\.Build\.rsp, exit 7, log: (.+?build\.log)\)\r?$')
  $logPath = if ($logMatch.Success) { $logMatch.Groups[1].Value.Trim() } else { '' }
  $logHasSentinel = ($logPath -and (Test-Path -LiteralPath $logPath) -and (Get-Content -LiteralPath $logPath -Raw).Contains($sentinelFail))
  Check 'nonzero build exits nonzero and reports case, exit code, and build.log path' ($resFail.Exited -and $resFail.ExitCode -ne 0 -and $logMatch.Success) "(exit=$($resFail.ExitCode), log=$logPath)"
  Check 'retained build.log keeps the failing build sentinel on disk' $logHasSentinel "(log=$logPath)"
  Check 'failing build never prints build.log sentinel to stdout or stderr' ((-not $stdoutFail.Contains($sentinelFail)) -and (-not $stderrFail.Contains($sentinelFail)))
} finally {
  Remove-Item -LiteralPath $work -Recurse -Force -ErrorAction Ignore
}
if ($failed) { "$failed check(s) failed"; exit 1 }
'all checks passed'
