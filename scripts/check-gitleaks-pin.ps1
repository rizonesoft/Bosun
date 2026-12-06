# Advisory check comparing the SHA-256-pinned gitleaks version against upstream GitHub releases (D00 T07 §10).
# Logs a notice when a newer release exists, logs up-to-date when equal, and logs a warning without failing when
# upstream cannot be reached. Never downloads or auto-upgrades gitleaks: pin updates are reviewed manually.
#
#   pwsh scripts/check-gitleaks-pin.ps1 -PinnedVersion 8.30.1
#   pwsh scripts/check-gitleaks-pin.ps1 -PinnedVersion 8.30.1 -ReleaseUrl <url or file:// URI>
[CmdletBinding()]
param(
  [Parameter(Mandatory)][string]$PinnedVersion,
  [string]$ReleaseUrl = 'https://api.github.com/repos/gitleaks/gitleaks/releases/latest',
  [ValidateRange(1, 120)][int]$TimeoutSeconds = 15
)
$ErrorActionPreference = 'Stop'
[Console]::OutputEncoding = [Text.UTF8Encoding]::new($false)

function Parse-SemVer([string]$raw) {
  $clean = $raw.Trim().TrimStart('v', 'V')
  if ($clean -notmatch '^(\d+)\.(\d+)\.(\d+)$') { return $null }
  [version]::new([int]$Matches[1], [int]$Matches[2], [int]$Matches[3])
}

$pinned = Parse-SemVer $PinnedVersion
if ($null -eq $pinned) {
  [Console]::Error.WriteLine("check-gitleaks-pin: invalid pinned version '$PinnedVersion' (expected MAJOR.MINOR.PATCH)")
  exit 1
}
$pinnedStr = "$($pinned.Major).$($pinned.Minor).$($pinned.Build)"

function Emit-Warning([string]$reason) {
  $msg = "check-gitleaks-pin: warning: could not check upstream gitleaks releases ($reason); continuing with pinned gitleaks $pinnedStr"
  [Console]::Out.WriteLine($msg)
  if ($env:GITHUB_ACTIONS -eq 'true') { [Console]::Out.WriteLine("::warning::$msg") }
}

try {
  $uri = [uri]$ReleaseUrl
  if ($uri.IsFile) {
    $rawJson = [IO.File]::ReadAllText($uri.LocalPath, [Text.UTF8Encoding]::new($false, $true))
    $release = $rawJson | ConvertFrom-Json -ErrorAction Stop
  } else {
    $headers = @{ 'User-Agent' = 'Bosun-gitleaks-pin-check'; 'Accept' = 'application/vnd.github+json' }
    if ($env:GH_TOKEN -and $uri.Scheme -ieq 'https' -and $uri.Host -ieq 'api.github.com') {
      $headers['Authorization'] = "Bearer $($env:GH_TOKEN)"
    }
    $release = Invoke-RestMethod -Uri $ReleaseUrl -Headers $headers -TimeoutSec $TimeoutSeconds -ErrorAction Stop
  }
} catch {
  Emit-Warning $_.Exception.Message
  exit 0
}

$tag = if ($null -ne $release -and $release.PSObject.Properties['tag_name']) { "$($release.tag_name)" } else { '' }
$latest = Parse-SemVer $tag
if ($null -eq $latest) {
  Emit-Warning "unexpected release tag '$tag'"
  exit 0
}
$latestStr = "$($latest.Major).$($latest.Minor).$($latest.Build)"

if ($latest -gt $pinned) {
  $msg = "check-gitleaks-pin: notice: newer gitleaks $latestStr is available (pinned: $pinnedStr); review checksums and update the SHA-256 pin manually (never auto-upgraded)"
  [Console]::Out.WriteLine($msg)
  if ($env:GITHUB_ACTIONS -eq 'true') { [Console]::Out.WriteLine("::notice::$msg") }
} elseif ($latest -lt $pinned) {
  $msg = "check-gitleaks-pin: notice: pinned gitleaks $pinnedStr is ahead of upstream $latestStr (upstream release may have been withdrawn); keeping pinned gitleaks $pinnedStr"
  [Console]::Out.WriteLine($msg)
  if ($env:GITHUB_ACTIONS -eq 'true') { [Console]::Out.WriteLine("::notice::$msg") }
} else {
  [Console]::Out.WriteLine("check-gitleaks-pin: up-to-date: pinned gitleaks $pinnedStr matches upstream $latestStr")
}
exit 0
