<#
.SYNOPSIS
    Copy x200-* build artifacts to the ThinkPad X200 and unpack them into a
    private prefix. System Mesa on the laptop is never touched.

.DESCRIPTION
    Uses the OpenSSH client that ships with Windows (ssh.exe / scp.exe).

    1. copies the tarball(s) plus x200-install.sh, x200-env.sh and
       x200-probe.sh to ~/x200-incoming on the laptop
    2. runs x200-install.sh there, which unpacks into
           <prefix>/mesa/<build>/ , <prefix>/mesa/current -> <build>
       (and vktools/, cts/ for the other artifact kinds)
    3. optionally runs the read-only inventory script and fetches its report

    Default prefix is ~/x200-mesa (no root needed). With -System the prefix is
    /opt/x200-mesa; the directory is created once with sudo, which asks for the
    password interactively on your terminal (ssh -t), and is owned by your user
    afterwards.

    To use the private build on the laptop:   source ~/x200-mesa/x200-env.sh

.PARAMETER Target
    ssh destination: user@address, address, or an alias from ~/.ssh/config.

.PARAMETER Artifact
    One or more tarballs. Default: the newest x200-mesa-*, x200-vktools-* and
    x200-deqp-vk-* in <repo>\artifacts (whichever exist). For Mesa the
    default is the newest debugoptimized build (-Action mesa); with -Release
    the newest release build (-Action mesa-release,
    x200-mesa-...-g4vk-<hash>-release-<march>). EXPERIMENT builds are never
    picked by default; pass them with -Artifact.

.PARAMETER Release
    Pick the newest release-type Mesa artifact instead of the newest
    debugoptimized one. The laptop shows the build id with "-release".

.PARAMETER ProbeOnly
    Do not deploy anything; only copy and run x200-probe.sh and fetch the report
    into <repo>\reference\x200-probe\.

.EXAMPLE
    .\scripts\deploy-to-x200.ps1 -Target user@192.0.2.50
.EXAMPLE
    .\scripts\deploy-to-x200.ps1 -Target x200 -Release -Keep 10
.EXAMPLE
    .\scripts\deploy-to-x200.ps1 -Target x200 -System
.EXAMPLE
    .\scripts\deploy-to-x200.ps1 -Target x200 -ProbeOnly
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$Target,
    [string[]]$Artifact = @(),
    [string]$Prefix = '~/x200-mesa',
    [switch]$System,
    [switch]$Release,
    [int]$Port = 22,
    [string]$IdentityFile = '',
    [int]$Keep = 10,
    [switch]$Probe,
    [switch]$ProbeOnly,
    [switch]$DryRun
)

Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'

$ScriptsDir = $PSScriptRoot
$RepoRoot = Split-Path -Parent $ScriptsDir
$ArtifactDir = Join-Path $RepoRoot 'artifacts'
$Incoming = 'x200-incoming'          # relative to the remote home directory

function Write-Step([string]$Text) { Write-Host "==> $Text" -ForegroundColor Cyan }

foreach ($tool in 'ssh', 'scp') {
    if (-not (Get-Command $tool -ErrorAction SilentlyContinue)) {
        throw "$tool.exe not found on PATH. Enable the Windows 'OpenSSH Client' optional feature."
    }
}

# Values that end up inside a single-quoted remote shell word.
if ($Prefix -match "['`"\s;&|<>`$\\]") { throw "Prefix contains characters that are not allowed: $Prefix" }
if ($Target -match "\s") { throw "Target must not contain whitespace: $Target" }

$sshOpts = @('-o', 'ConnectTimeout=10', '-p', "$Port")
$scpOpts = @('-o', 'ConnectTimeout=10', '-P', "$Port")
if ($IdentityFile) {
    $sshOpts += @('-i', $IdentityFile)
    $scpOpts += @('-i', $IdentityFile)
}

function Invoke-Ssh {
    param([string]$RemoteCommand, [switch]$Tty)
    $a = @() + $sshOpts
    if ($Tty) { $a += '-t' }
    $a += @($Target, $RemoteCommand)
    if ($DryRun) { Write-Host "DRY-RUN ssh $($a -join ' ')"; return }
    & ssh @a
    if ($LASTEXITCODE -ne 0) { throw "ssh command failed (exit $LASTEXITCODE): $RemoteCommand" }
}

function Copy-ToTarget {
    param([string[]]$LocalFiles, [string]$RemoteDir)
    $a = @() + $scpOpts + $LocalFiles + @("${Target}:$RemoteDir/")
    if ($DryRun) { Write-Host "DRY-RUN scp $($a -join ' ')"; return }
    & scp @a
    if ($LASTEXITCODE -ne 0) { throw "scp failed (exit $LASTEXITCODE)" }
}

function Copy-FromTarget {
    param([string]$RemoteFile, [string]$LocalDir)
    $a = @() + $scpOpts + @("${Target}:$RemoteFile", $LocalDir)
    if ($DryRun) { Write-Host "DRY-RUN scp $($a -join ' ')"; return }
    & scp @a
    if ($LASTEXITCODE -ne 0) { throw "scp failed (exit $LASTEXITCODE)" }
}

function Get-DefaultArtifacts {
    $found = @()
    if (-not (Test-Path $ArtifactDir)) { return $found }
    foreach ($pattern in 'x200-mesa-*.tar.*', 'x200-vktools-*.tar.*', 'x200-deqp-vk-*.tar.*') {
        $candidates = Get-ChildItem -Path $ArtifactDir -Filter $pattern -File -ErrorAction SilentlyContinue
        if ($pattern -like 'x200-mesa-*') {
            # Never an experiment build by default; the build type as asked.
            $candidates = $candidates | Where-Object { $_.Name -notmatch '-EXPERIMENT-' } |
                Where-Object { ($_.Name -match '-release-[^-]+\.tar\.') -eq [bool]$Release }
        }
        $newest = $candidates | Sort-Object LastWriteTime -Descending | Select-Object -First 1
        if ($newest) { $found += $newest.FullName }
    }
    return $found
}

# --- what to send -------------------------------------------------------------
$helpers = @('x200-install.sh', 'x200-env.sh', 'x200-probe.sh') | ForEach-Object { Join-Path $ScriptsDir $_ }
foreach ($h in $helpers) {
    if (-not (Test-Path $h)) { throw "missing helper script: $h" }
    # A CRLF helper would fail on the laptop with "bad interpreter" / "$'\r': command not found".
    $bytes = [System.IO.File]::ReadAllBytes($h)
    if ($bytes -contains 13) { throw "$h contains CR characters (CRLF line endings). Re-checkout with LF: git add --renormalize ." }
}

$artifacts = @()
if (-not $ProbeOnly) {
    if ($Artifact.Count -gt 0) {
        foreach ($a in $Artifact) {
            if (-not (Test-Path $a)) { throw "artifact not found: $a" }
            $artifacts += (Resolve-Path $a).Path
        }
    } else {
        $artifacts = @(Get-DefaultArtifacts)
    }
    if ($artifacts.Count -eq 0) {
        throw "no artifacts to deploy: nothing matching x200-*.tar.* in $ArtifactDir. Build first (toolchain\run.ps1 -Action mesa) or pass -Artifact."
    }
    foreach ($a in $artifacts) {
        $leaf = Split-Path -Leaf $a
        if ($leaf -notmatch '^x200-(mesa|vktools|deqp-vk)-[A-Za-z0-9._+-]+\.tar\.(zst|xz|gz)$') {
            throw "unexpected artifact name '$leaf' (expected x200-mesa-*, x200-vktools-* or x200-deqp-vk-* .tar.zst/.xz/.gz)"
        }
    }
}

# --- connectivity -------------------------------------------------------------
Write-Step "checking ssh connection to $Target (port $Port)"
if (-not $DryRun) {
    # No double quotes in remote commands: Windows PowerShell 5.1 mangles them
    # when passing arguments to native programs.
    & ssh @sshOpts $Target 'uname -srm; . /etc/os-release 2>/dev/null; echo $PRETTY_NAME; id -un'
    if ($LASTEXITCODE -ne 0) {
        throw ("cannot reach '$Target' over ssh (exit $LASTEXITCODE). Is the laptop powered on and on the network? " +
               "Pass -Target user@ip-address if the host alias does not resolve.")
    }
}

Invoke-Ssh "mkdir -p $Incoming"
Write-Step "copying helper scripts"
Copy-ToTarget -LocalFiles $helpers -RemoteDir $Incoming

if (-not $ProbeOnly) {
    foreach ($a in $artifacts) {
        $mb = [math]::Round((Get-Item $a).Length / 1MB, 1)
        Write-Step "copying $(Split-Path -Leaf $a) ($mb MB)"
        Copy-ToTarget -LocalFiles @($a) -RemoteDir $Incoming
    }

    $remote = "bash $Incoming/x200-install.sh --keep $Keep"
    if ($System) { $remote += ' --system' } else { $remote += " --prefix '$Prefix'" }
    foreach ($a in $artifacts) { $remote += " $Incoming/$(Split-Path -Leaf $a)" }

    Write-Step "installing on $Target"
    # -t: sudo (only with -System, only the first time) must be able to prompt.
    Invoke-Ssh -RemoteCommand $remote -Tty:$System

    # The tarballs are no longer needed on the laptop once unpacked.
    $cleanup = 'rm -f'
    foreach ($a in $artifacts) { $cleanup += " $Incoming/$(Split-Path -Leaf $a)" }
    Invoke-Ssh $cleanup
}

if ($Probe -or $ProbeOnly) {
    $stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
    $remoteReport = "$Incoming/x200-probe-$stamp.txt"
    Write-Step "running read-only inventory (x200-probe.sh)"
    Invoke-Ssh "bash $Incoming/x200-probe.sh $remoteReport"
    $localDir = Join-Path $RepoRoot 'reference\x200-probe'
    if (-not $DryRun -and -not (Test-Path $localDir)) { New-Item -ItemType Directory -Path $localDir -Force | Out-Null }
    Copy-FromTarget -RemoteFile $remoteReport -LocalDir $localDir
    if (-not $DryRun) {
        Write-Host "Probe report: $(Join-Path $localDir "x200-probe-$stamp.txt")" -ForegroundColor Green
    }
}

if (-not $ProbeOnly) {
    $shown = $Prefix
    if ($System) { $shown = '/opt/x200-mesa' }
    Write-Host ''
    Write-Host "Deployed. On the laptop:  source $shown/x200-env.sh" -ForegroundColor Green
}
