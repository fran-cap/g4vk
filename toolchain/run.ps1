<#
.SYNOPSIS
    Windows entry point for the X200 Linux build toolchain (Docker Desktop path).

.DESCRIPTION
    Checks prerequisites, builds the ubuntu:22.04 toolchain image, creates the
    named volume that holds sources / build trees / ccache on a Linux
    filesystem, and runs the build scripts inside the container.

    Artifacts (tarballs) are written to <repo>\artifacts.

    Nothing here needs elevation, and nothing here tries to change boot
    configuration or Windows features: if the hypervisor is not running the
    script explains what to do (see docs\toolchain.md) and stops.

.PARAMETER Action
    check         only report the state of the prerequisites (default)
    image         build the toolchain image
    mesa          build Mesa            (toolchain/build-mesa.sh), development
                  build type (debugoptimized)
    mesa-release  build Mesa, shipped build type (build-mesa.sh --buildtype
                  release): own build dir mesa-<march>-release, own stage
                  tree, artifact x200-mesa-...-g4vk-<hash>-release-<march>
    cts           build Vulkan CTS      (toolchain/build-cts.sh)
    vulkan-tools  build vkcube etc.     (toolchain/build-vulkan-tools.sh)
    all           image + mesa + vulkan-tools + cts
    simtest       g4sim tests against the last mesa build (toolchain/simtest.sh)
    shim-gate     gate B: vulkaninfo and dEQP-VK on the no-op drm-shim
                  (toolchain/shim-gate.sh)
    texemu        lowering-equivalence harness: g4vk's texture lowering run
                  inside a separate lavapipe build over dEQP-VK cube, shadow,
                  gather and view groups (toolchain/texemu.sh)
    validate      g4val command-stream validation under the modelling
                  drm-shim: rules, differential and movement modes over
                  dEQP-VK case lists and g4bench (toolchain/validate.sh)
    apps          build the release applications (toolchain/build-apps.sh:
                  Quake3e, optionally vkQuake 1.13.1); docs/release-apps.md
    apps-shim     first run of the release applications on g4vk under a
                  drm-shim with Xvfb (toolchain/apps-shim.sh): driver
                  messages, crashes and validator findings per application
    shell         interactive shell in the container; with -ScriptArgs, runs
                  them as one non-interactive bash -c command instead

.PARAMETER Memory
    Memory cap of the container (docker --memory and --memory-swap, default
    4g). An uncapped build has hung the whole WSL VM before. Empty: no cap.

.PARAMETER Jobs
    Parallel jobs, passed to the script as --jobs (default 2, which goes with
    the 4g cap). 0: the script's own default, usually from CPU count and RAM.

.PARAMETER March
    Value for -march/-mtune (default core2; "penryn" enables SSE4.1 codegen,
    "none" disables the flag).

.PARAMETER ScriptArgs
    Extra arguments passed verbatim to the build script, e.g.
    -ScriptArgs '--tests','--clean'

.EXAMPLE
    .\toolchain\run.ps1 -Action check
.EXAMPLE
    .\toolchain\run.ps1 -Action mesa -March core2
.EXAMPLE
    .\toolchain\run.ps1 -Action mesa -ScriptArgs '--tests'
.EXAMPLE
    .\toolchain\run.ps1 -Action mesa-release -Slot hw -Memory 4g -Jobs 2
.EXAMPLE
    .\toolchain\run.ps1 -Action simtest -ScriptArgs '--deqp','glsl.operator'
.EXAMPLE
    .\toolchain\run.ps1 -Action shim-gate -ScriptArgs '--full'
.EXAMPLE
    .\toolchain\run.ps1 -Action validate -Memory 4g -ScriptArgs '--tier','quick'
.EXAMPLE
    .\toolchain\run.ps1 -Action texemu -Memory 4g -Jobs 2 -ScriptArgs '--only','shadow,gather'
.EXAMPLE
    .\toolchain\run.ps1 -Action shell -ScriptArgs 'ls /work/build'

.NOTES
    The mounts follow the location of this script: run from a git worktree,
    the worktree's toolchain\ and driver\ are mounted and its artifacts\
    receives the tarball, while the Mesa source, build directory and ccache
    in the named volume are shared with every other checkout. Only one
    container runs at a time (check "docker ps" first).
#>
[CmdletBinding()]
param(
    [ValidateSet('check', 'image', 'mesa', 'mesa-release', 'cts', 'vulkan-tools', 'all', 'simtest', 'shim-gate', 'validate', 'apps', 'apps-shim', 'texemu', 'shell')]
    [string]$Action = 'check',
    [string]$March = 'core2',
    [int]$Jobs = 2,
    [string]$Memory = '4g',
    [string]$Image = 'x200-toolchain:jammy',
    [string]$Volume = 'x200-work',
    # Name of a private slot in the volume (see docs/toolchain.md, "Slots").
    # With a slot the Mesa source tree, the Mesa stage trees (debugoptimized
    # and release) and the Mesa build trees (debugoptimized, release and
    # their g4val --tests builds) are the slot's own copies, mounted at the
    # usual paths, so containers of different slots can run at the same time.
    [string]$Slot = '',
    [switch]$NoCache,
    [string[]]$ScriptArgs = @()
)

Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'

$ToolchainDir = $PSScriptRoot
$RepoRoot = Split-Path -Parent $ToolchainDir
$ArtifactDir = Join-Path $RepoRoot 'artifacts'
$DriverDir = Join-Path $RepoRoot 'driver'

function Write-Step([string]$Text) { Write-Host "==> $Text" -ForegroundColor Cyan }

function Invoke-Native {
    # Runs a native command with inherited console streams and throws on a
    # non-zero exit code. (No 2>&1 here: under PowerShell 5.1 that would turn
    # every stderr line of docker into a terminating error.)
    param([Parameter(Mandatory)][string]$File, [string[]]$Arguments = @())
    & $File @Arguments
    if ($LASTEXITCODE -ne 0) {
        throw "$File $($Arguments -join ' ') failed with exit code $LASTEXITCODE"
    }
}

function Test-NativeQuiet([string]$CommandLine) {
    # Exit-code-only probe through cmd.exe so that stderr noise never reaches
    # PowerShell's error stream.
    cmd.exe /d /c "$CommandLine >nul 2>&1"
    return ($LASTEXITCODE -eq 0)
}

function Get-Prerequisites {
    $r = [ordered]@{
        DockerCli         = $false
        HypervisorPresent = $false
        FirmwareVirt      = $null
        VmPlatformFeature = $null
        WslFeature        = $null
        DockerDaemon      = $false
    }
    $r.DockerCli = [bool](Get-Command docker -ErrorAction SilentlyContinue)
    try {
        $r.HypervisorPresent = [bool](Get-CimInstance Win32_ComputerSystem).HypervisorPresent
    } catch { }
    try {
        $r.FirmwareVirt = (Get-CimInstance Win32_Processor | Select-Object -First 1).VirtualizationFirmwareEnabled
    } catch { }
    try {
        # Win32_OptionalFeature is readable without elevation
        # (InstallState 1 = enabled, 2 = disabled); Get-WindowsOptionalFeature is not.
        $f = Get-CimInstance Win32_OptionalFeature -Filter "Name='VirtualMachinePlatform' OR Name='Microsoft-Windows-Subsystem-Linux'"
        foreach ($x in $f) {
            if ($x.Name -eq 'VirtualMachinePlatform') { $r.VmPlatformFeature = ($x.InstallState -eq 1) }
            if ($x.Name -eq 'Microsoft-Windows-Subsystem-Linux') { $r.WslFeature = ($x.InstallState -eq 1) }
        }
    } catch { }
    if ($r.DockerCli) { $r.DockerDaemon = Test-NativeQuiet 'docker info' }
    return $r
}

function Show-Prerequisites($p) {
    Write-Host ''
    Write-Host 'Prerequisites'
    Write-Host ('  docker CLI on PATH ............... {0}' -f $p.DockerCli)
    Write-Host ('  virtualization on in firmware .... {0}' -f $p.FirmwareVirt)
    Write-Host ('  VirtualMachinePlatform feature ... {0}' -f $p.VmPlatformFeature)
    Write-Host ('  WSL feature ...................... {0}' -f $p.WslFeature)
    Write-Host ('  Windows hypervisor running ....... {0}' -f $p.HypervisorPresent)
    Write-Host ('  docker daemon reachable .......... {0}' -f $p.DockerDaemon)
    Write-Host ''
}

function Assert-Prerequisites($p) {
    if (-not $p.DockerCli) {
        throw 'docker.exe is not on PATH. Install Docker Desktop, or use toolchain/run-wsl.sh from inside WSL instead.'
    }
    if (-not $p.HypervisorPresent) {
        $msg = @(
            'The Windows hypervisor is not running (Win32_ComputerSystem.HypervisorPresent = False).',
            'Docker Desktop and WSL2 cannot start without it; this script will not try to start them.',
            '',
            'Most likely cause on this machine: hypervisorlaunchtype is Off in the boot configuration.'
        )
        if ($p.VmPlatformFeature -eq $false) {
            $msg += 'Additionally the VirtualMachinePlatform Windows feature is disabled.'
        }
        if ($p.FirmwareVirt -eq $false) {
            $msg += 'Additionally virtualization (SVM / VT-x) is disabled in the firmware setup.'
        }
        $msg += @(
            '',
            'One-time fix, from an ELEVATED prompt, then reboot (details: docs\toolchain.md, section',
            '"Enabling the Linux build path"):',
            '    bcdedit /set hypervisorlaunchtype auto',
            'If bcdedit answers "The boot configuration data store could not be opened":',
            '    mountvol S: /S',
            '    bcdedit /store S:\EFI\Microsoft\Boot\BCD /set "{default}" hypervisorlaunchtype auto',
            '    mountvol S: /D'
        )
        throw ($msg -join [Environment]::NewLine)
    }
    if (-not $p.DockerDaemon) {
        throw ('The docker daemon is not reachable ("docker info" failed). Start Docker Desktop, wait until ' +
               'it reports "Engine running", then run this again. Alternative without Docker Desktop: toolchain/run-wsl.sh.')
    }
}

function Build-Image {
    Write-Step "docker build $Image"
    $a = @('build', '-t', $Image, '-f', (Join-Path $ToolchainDir 'Dockerfile'))
    if ($NoCache) { $a += '--no-cache' }
    $a += $ToolchainDir
    Invoke-Native docker $a
}

function Test-Image { return (Test-NativeQuiet "docker image inspect $Image") }

function Initialize-Volume {
    if (-not (Test-NativeQuiet "docker volume inspect $Volume")) {
        Write-Step "docker volume create $Volume"
        Invoke-Native docker @('volume', 'create', $Volume)
    }
    if (-not (Test-Path $ArtifactDir)) { New-Item -ItemType Directory -Path $ArtifactDir | Out-Null }
}

function Get-RunArguments([switch]$Interactive) {
    $a = @('run', '--rm')
    if ($Interactive) { $a += '-it' }
    if ($Memory) { $a += @('--memory', $Memory, '--memory-swap', $Memory) }
    $a += @(
        '-v', "${Volume}:/work",
        '-v', "${ToolchainDir}:/toolchain:ro",
        '-v', "${DriverDir}:/driver:ro",
        '-v', "${ArtifactDir}:/out",
        '-e', "X200_MARCH=$March"
    )
    if ($Slot) {
        if ($Slot -notmatch '^[A-Za-z0-9_-]+$') { throw "invalid -Slot name '$Slot'" }
        $pairs = @(
            @('src-mesa', '/work/src/mesa'),
            @('stage-mesa', "/work/stage/mesa-$March"),
            @('build-mesa', "/work/build/mesa-$March"),
            @('build-mesa-g4val', "/work/build/mesa-$March-g4val"),
            @('stage-mesa-release', "/work/stage/mesa-$March-release"),
            @('build-mesa-release', "/work/build/mesa-$March-release"),
            @('build-mesa-release-g4val', "/work/build/mesa-$March-release-g4val")
        )
        foreach ($p in $pairs) {
            $a += @('--mount', "type=volume,src=$Volume,dst=$($p[1]),volume-subpath=slots/$Slot/$($p[0])")
        }
        $a += @('-e', "X200_SLOT=$Slot")
    }
    $a += $Image
    return $a
}

function Initialize-SlotReleaseTrees {
    # The release trees were added to the slots after slot-init.sh had
    # created most of them, and a volume subpath must exist before it can be
    # mounted. The source tree and the debugoptimized trees are not created
    # here: a slot that slot-init.sh never initialised fails to mount.
    if (-not $Slot) { return }
    $d = "/work/slots/$Slot"
    Invoke-Native docker @('run', '--rm', '-v', "${Volume}:/work", $Image, 'bash', '-c',
        "if [ -d $d/src-mesa ]; then mkdir -p $d/stage-mesa-release $d/build-mesa-release $d/build-mesa-release-g4val; fi")
}

function Show-UntrackedBuildInput {
    # The build name g4vk-<hash> covers every file the overlay copies,
    # tracked or not (docs/toolchain.md, "Build name"). Name untracked,
    # not ignored files among them, so that a build of a tree that git
    # cannot reproduce is noticed.
    if (-not (Get-Command git -ErrorAction SilentlyContinue)) { return }
    $paths = @('driver/mesa-wiring.patch', 'driver/patches', 'driver/src/intel/vulkan_gen4')
    $out = & git -C $RepoRoot status --porcelain --untracked-files=all -- @paths 2>$null
    if ($LASTEXITCODE -ne 0) { return }
    $extra = @($out | Where-Object { $_ -like '`?`? *' -and $_ -notlike '*/vulkan_gen4/sim/*' })
    if ($extra.Count -gt 0) {
        Write-Warning ("untracked files in the driver overlay are part of the build and of its g4vk-<hash>: " +
                       (($extra | ForEach-Object { $_.Substring(3) }) -join ', '))
    }
}

function Invoke-BuildScript([string]$Script, [string[]]$Extra = @()) {
    if ($Script -eq 'build-mesa.sh') { Show-UntrackedBuildInput }
    if (-not (Test-Image)) { Build-Image }
    Initialize-Volume
    Initialize-SlotReleaseTrees
    $inner = @('bash', "/toolchain/$Script", '--march', $March)
    if ($Jobs -gt 0) { $inner += @('--jobs', "$Jobs") }
    $inner += $Extra
    $inner += $ScriptArgs
    Write-Step "$Script $($inner[2..($inner.Count - 1)] -join ' ')"
    Invoke-Native docker ((Get-RunArguments) + $inner)
}

# ---------------------------------------------------------------------------

$prereq = Get-Prerequisites
Show-Prerequisites $prereq

if ($Action -eq 'check') {
    try {
        Assert-Prerequisites $prereq
        Write-Host 'All prerequisites for the Docker build path are met.' -ForegroundColor Green
        exit 0
    } catch {
        Write-Host $_.Exception.Message -ForegroundColor Yellow
        exit 1
    }
}

try {
    Assert-Prerequisites $prereq
} catch {
    Write-Host $_.Exception.Message -ForegroundColor Red
    exit 2
}

switch ($Action) {
    'image'        { Build-Image }
    'mesa'         { Invoke-BuildScript 'build-mesa.sh' }
    'mesa-release' { Invoke-BuildScript 'build-mesa.sh' @('--buildtype', 'release') }
    'cts'          { Invoke-BuildScript 'build-cts.sh' }
    'vulkan-tools' { Invoke-BuildScript 'build-vulkan-tools.sh' }
    'apps'         { Invoke-BuildScript 'build-apps.sh' }
    { $_ -in 'simtest', 'shim-gate', 'validate', 'apps-shim', 'texemu' } {
        # Test actions: pass the script's exit status through (simtest,
        # shim-gate, apps-shim and texemu: 0 pass, 1 fail, 2 setup error; validate:
        # 0 clean, sum of 1 findings, 2 diff, 4 crash, 8 setup error)
        # instead of a terminating error.
        try {
            Invoke-BuildScript "$Action.sh"
        } catch {
            $code = $LASTEXITCODE
            if (-not $code) { $code = 2 }
            Write-Host $_.Exception.Message -ForegroundColor Red
            exit $code
        }
        exit 0
    }
    'all' {
        Build-Image
        Invoke-BuildScript 'build-mesa.sh'
        Invoke-BuildScript 'build-vulkan-tools.sh'
        Invoke-BuildScript 'build-cts.sh'
    }
    'shell' {
        if (-not (Test-Image)) { Build-Image }
        Initialize-Volume
        Initialize-SlotReleaseTrees
        if ($ScriptArgs.Count -gt 0) {
            Invoke-Native docker ((Get-RunArguments) + @('bash', '-c', ($ScriptArgs -join ' ')))
        } else {
            Invoke-Native docker ((Get-RunArguments -Interactive) + @('bash'))
        }
    }
}

Write-Host ''
Write-Host "Artifacts: $ArtifactDir" -ForegroundColor Green
Get-ChildItem $ArtifactDir -Filter 'x200-*.tar.*' -ErrorAction SilentlyContinue |
    Sort-Object LastWriteTime -Descending |
    Select-Object -First 6 Name, @{ n = 'MB'; e = { [math]::Round($_.Length / 1MB, 1) } }, LastWriteTime |
    Format-Table -AutoSize
