#requires -Version 7.0
<#
.SYNOPSIS
    Rebuilds the git-ignored reference\ directory (Intel PRMs, datasheets, Lenovo HMM, Khronos specs).

.DESCRIPTION
    Idempotent. For every entry in the table below:
      - if the file exists and its SHA256 matches, it is skipped;
      - otherwise it is downloaded with curl.exe to a .part file, checked for the expected
        magic bytes (dead links commonly return HTML), hashed, and moved into place.
    Nothing downloaded is ever executed. See docs\reference-manifest.md for titles, licences and notes.

    Wayback Machine URLs use the "id_" form with a pinned timestamp so the original bytes are returned.

.PARAMETER Force
    Re-download everything, even files that are present and verified.

.PARAMETER Only
    Wildcard filter on the relative path, e.g. -Only 'intel-prm-g45\*'.

.EXAMPLE
    pwsh -File scripts\fetch-reference.ps1
#>
[CmdletBinding()]
param(
    [switch]$Force,
    [string]$Only = '*'
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$RepoRoot = Split-Path -Parent $PSScriptRoot
$RefRoot  = Join-Path $RepoRoot 'reference'
$UserAgent = 'Mozilla/5.0 (Windows NT 10.0; Win64; x64) reference-fetch'

$XORG = 'https://www.x.org/docs/intel'
$WB   = 'https://web.archive.org/web'

# Kind: pdf  -> must start with %PDF
#       text -> must not look like an HTML error page
#       html -> must contain the string in Expect
$Files = @(
    # --- Intel 965 Express / G35 PRM (Gen4) ---
    @{ Path='intel-prm-965-g35\VOL_1_graphics_core.pdf';      Kind='pdf'; Sha256='d8a515219c2ceba7d1b36997b3f0ee557d8af7c587981a961a3bf473a8cffd69'; Url="$XORG/965/VOL_1_graphics_core.pdf" }
    @{ Path='intel-prm-965-g35\VOL_2_3D_media.pdf';           Kind='pdf'; Sha256='ad75a29e29f27ca4545e131a1605c0f4ede953b80395cc8bd3862b03be450904'; Url="$XORG/965/VOL_2_3D_media.pdf" }
    @{ Path='intel-prm-965-g35\VOL_3_display_registers.pdf';  Kind='pdf'; Sha256='0353cd0c26fd1f52fd5aab75104e2c6b01de58581f329ef34f00175520b9f3bc'; Url="$XORG/965/VOL_3_display_registers.pdf" }
    @{ Path='intel-prm-965-g35\VOL_4_subsystem_core.pdf';     Kind='pdf'; Sha256='8781c4ca7935ab9bbecc45c22bf88aad19787b1e2f783d20650f84a2e2ceb888'; Url="$XORG/965/VOL_4_subsystem_core.pdf" }

    # --- Intel G45 / 4 Series PRM (Gen4.5, covers GM45) ---
    @{ Path='intel-prm-g45\Vol_1a_G45_core_updated.pdf';      Kind='pdf'; Sha256='0e4d63c1f10a650c8c56dc9d53c3d61b28099f05e7504381e124c6d25be536ef'; Url="$XORG/G45/Vol_1a_G45_core_updated.pdf" }
    @{ Path='intel-prm-g45\Vol_1b_G45_core.pdf';              Kind='pdf'; Sha256='20f4f4ca54fd75825148a453f6c435b38613e8eb9f695e1c6ff3b2d7c767c4e9'; Url="$XORG/G45/Vol_1b_G45_core.pdf" }
    @{ Path='intel-prm-g45\Vol_2_G45_3dmedia.pdf';            Kind='pdf'; Sha256='f9b4d21c612b7bcb448c5545955b7cc3a87ba65a7207783fead42180890fc4c0'; Url="$XORG/G45/Vol_2_G45_3dmedia.pdf" }
    @{ Path='intel-prm-g45\Vol_3_G45_register.pdf';           Kind='pdf'; Sha256='e9357ccdb2801307bd63fd76673f40d280138a75194655629fe31cda0b8793a2'; Url="$XORG/G45/Vol_3_G45_register.pdf" }
    @{ Path='intel-prm-g45\Vol_4_G45_subsystem.pdf';          Kind='pdf'; Sha256='dd5b1535e200e936d5155b4a256bbde56d6614802599c414b8e3a34b3b4c7398'; Url="$XORG/G45/Vol_4_G45_subsystem.pdf" }

    # --- Intel HD Graphics (Ironlake, Gen5) PRM: secondary cross-reference ---
    @{ Path='intel-prm-ironlake\IHD_OS_Vol_1_Part1_BJS.pdf';  Kind='pdf'; Sha256='a0f14b721b61ce456cf8e0172d4e29b624841b0e66e644536da7afeb1f767301'; Url="$XORG/HD/IHD_OS_Vol_1_Part1_BJS.pdf" }
    @{ Path='intel-prm-ironlake\IHD_OS_Vol_1_Part2_BJS.pdf';  Kind='pdf'; Sha256='7a1110d2f48215ad6386fdcd8344e3fb4bb099850e9fcd577174981b1b0e3804'; Url="$XORG/HD/IHD_OS_Vol_1_Part2_BJS.pdf" }
    @{ Path='intel-prm-ironlake\IHD_OS_Vol_1_Part3_BJS.pdf';  Kind='pdf'; Sha256='b2b6b287dd5f6e9eda460212791ce6b26f17e882db339bc75690e557df8a1284'; Url="$XORG/HD/IHD_OS_Vol_1_Part3_BJS.pdf" }
    @{ Path='intel-prm-ironlake\IHD_OS_Vol_1_Part4_BJS.pdf';  Kind='pdf'; Sha256='6c9a029cd1a59e2ecd2f514ac1586fa6bd42fc9677aabae70dbe0e7e177a6d67'; Url="$XORG/HD/IHD_OS_Vol_1_Part4_BJS.pdf" }
    @{ Path='intel-prm-ironlake\IHD_OS_Vol_1_Part5_BJS.pdf';  Kind='pdf'; Sha256='d38142e63d3ffaa80142b951a79a166aff57dd32e537d6cc9cf401022841e6c0'; Url="$XORG/HD/IHD_OS_Vol_1_Part5_BJS.pdf" }
    @{ Path='intel-prm-ironlake\IHD_OS_Vol_2_Part1_BJS.pdf';  Kind='pdf'; Sha256='4d1e171b3405f1ca94a6f266cd336ca59bc5137a3ddfeca62e48583424064040'; Url="$XORG/HD/IHD_OS_Vol_2_Part1_BJS.pdf" }
    @{ Path='intel-prm-ironlake\IHD_OS_Vol_2_Part2_BJS.pdf';  Kind='pdf'; Sha256='5f6b27e0e82d95fdef895316c33c0d1a8e64acb883f48fd746cba1c5dadcbb9f'; Url="$XORG/HD/IHD_OS_Vol_2_Part2_BJS.pdf" }
    @{ Path='intel-prm-ironlake\IHD_OS_Vol_3_Part1_BJS.pdf';  Kind='pdf'; Sha256='fdf57bf0d5c2ebce4e0acf8eabb3e1b388bb26e4f13b92b9e157f8932f792a6b'; Url="$XORG/HD/IHD_OS_Vol_3_Part1_BJS.pdf" }
    @{ Path='intel-prm-ironlake\IHD_OS_Vol_3_Part2_BJS.pdf';  Kind='pdf'; Sha256='2123fddcfb9051b2f10eda07fa97c8fa5b607d7acdd4871a5d84332b9e2ce6be'; Url="$XORG/HD/IHD_OS_Vol_3_Part2_BJS.pdf" }
    @{ Path='intel-prm-ironlake\IHD_OS_Vol_3_Part3_BJS.pdf';  Kind='pdf'; Sha256='c8cf4793fb5804da6885c32f327fa89a283366ed663912dab0e6e8ef9a7caa56'; Url="$XORG/HD/IHD_OS_Vol_3_Part3_BJS.pdf" }
    @{ Path='intel-prm-ironlake\IHD_OS_Vol_3_Part4_BJS.pdf';  Kind='pdf'; Sha256='26eef29c6235d9c05d00b6aec7c525d48d4c5b8f4a68b5c912a74563bf3e309d'; Url="$XORG/HD/IHD_OS_Vol_3_Part4_BJS.pdf" }
    @{ Path='intel-prm-ironlake\IHD_OS_Vol_4_Part1_BJS.pdf';  Kind='pdf'; Sha256='c5e9159bab60149ef47341c892f935888a6fe64ceca660ce2e1f233ae9210f93'; Url="$XORG/HD/IHD_OS_Vol_4_Part1_BJS.pdf" }
    @{ Path='intel-prm-ironlake\IHD_OS_Vol_4_Part2_BJS.pdf';  Kind='pdf'; Sha256='157d6d91ad0fbf210aa56497d76d38ab33c22bbd482437f7ac6896461e646837'; Url="$XORG/HD/IHD_OS_Vol_4_Part2_BJS.pdf" }

    # --- Chipset / CPU datasheets ---
    @{ Path='intel-chipset\320122-006_mobile-4-series-chipset-datasheet.pdf';        Kind='pdf'; Sha256='e95e79f0f3fcaaa3234fba9344ab27057633a5d31993217d67d62818df3c77c9'; Url='https://vgamuseum.info/images/doc/chipset/intel_mobile_gl40_gs45_gm45.pdf' }
    @{ Path='intel-chipset\320122_mobile-4-series-chipset-datasheet_intel-2008.pdf'; Kind='pdf'; Sha256='6220f5270d6ddba8994550cd98eaf45ff04c19b7c8ef7795dc173582c72494a3'; Url="$WB/20081031083806id_/http://www.intel.com:80/Assets/PDF/datasheet/320122.pdf" }
    @{ Path='intel-chipset\320123-013_mobile-4-series-gmch-spec-update.pdf';         Kind='pdf'; Sha256='fd95b3393df041b28f635519cbb8ac075c4bd97fdfb138ac07de7fdd0feceda2'; Url="$WB/20220817023549id_/https://www.intel.com/content/dam/doc/specification-update/mobile-4-express-chipset-family-graphics-memory-controller-hub-specification-update.pdf" }
    @{ Path='intel-chipset\316972_ich9-family-datasheet.pdf';                        Kind='pdf'; Sha256='886596d9a479c0c7c800076434a3cdb670a056ddb2573806cf7275175dc59e3e'; Url="$WB/20220120114411id_/http://www.intel.com/content/dam/doc/datasheet/io-controller-hub-9-datasheet.pdf" }
    @{ Path='intel-chipset\320120-004_core2-duo-mobile-45nm-datasheet.pdf';          Kind='pdf'; Sha256='cdb11519034de072ab9dc8b2f8115b43d99197e74ac8354a3a762abab2297df8'; Url="$WB/20160629153915id_/http://www.intel.com/content/dam/www/public/us/en/documents/datasheets/core2-duo-mobile-45nm-datasheet.pdf" }
    @{ Path='intel-chipset\320121_core2-mobile-45nm-spec-update.pdf';                Kind='pdf'; Sha256='9da4dbac70ed19edb5cd92e969bcdbaaf4a4a57996f42e47ba637b4dabd688ae'; Url="$WB/20120306135449id_/http://download.intel.com/design/mobile/specupdt/320121.pdf" }
    @{ Path='intel-chipset\gm45-gs45-gl40-embedded-product-brief.pdf';               Kind='pdf'; Sha256='3ef5a91652ce5936c205b940cfd6c1577e5d900f1ed59dd28676cd1770c171e3'; Url="$WB/20230628133457id_/https://www.mouser.com/datasheet/2/612/mobile-gm45-intel-gs45-gl40-express-chipsets-brief-257542.pdf" }
    @{ Path='intel-chipset\acpi_igd_opregion_spec_rev1.0.pdf';                       Kind='pdf'; Sha256='b7b3e89c6151e92e35cfe520078cfda3ee7b2a16ebe84f8aacc925ee3d9cbfc5'; Url="$WB/20200423010953id_/https://01.org/sites/default/files/documentation/acpi_igd_opregion_spec_0.pdf" }

    # --- Lenovo ---
    @{ Path='lenovo-x200\43y6632_09_x200_x200s_x201_hmm.pdf'; Kind='pdf'; Sha256='17a9d6db8230859dd9b4ea2d9f6027b1aaca80fead420e7909459f61fdf61d2b'; Url='https://download.lenovo.com/ibmdl/pub/pc/pccbbs/mobiles_pdf/43y6632_09.pdf' }

    # --- Khronos ---
    @{ Path='khronos\vkspec-1.1.127-core.pdf';                Kind='pdf';  Sha256='8f9c811203ef68bd17605204ceee15f05316ad59b3056475cc1a93196573901b'; Url="$WB/20191105141524id_/https://www.khronos.org/registry/vulkan/specs/1.1/pdf/vkspec.pdf" }
    @{ Path='khronos\vkspec-1.1.136-all-extensions.pdf';      Kind='pdf';  Sha256='9bf3fe3c4bde8ac7a161b4063613bb8181ed16ba0440586a45fa142303e82d55'; Url="$WB/20200404084828id_/https://www.khronos.org/registry/vulkan/specs/1.1-extensions/pdf/vkspec.pdf" }
    @{ Path='khronos\SPIRV-1.3-rev7-unified.html';            Kind='html'; Sha256='8917d47c2d56b5e87373a828e79ab3fb3aa552614b323e4308e592aaf8ea9799'; Expect='Version 1.3, Revision 7'; Url="$WB/20190430051352id_/https://www.khronos.org/registry/spir-v/specs/unified1/SPIRV.html" }
    @{ Path='khronos\SPIRV-1.5-rev2-unified.pdf';             Kind='pdf';  Sha256='deea9df929d56da5a9e89da608a2bb0e3c5628492b6418bf9778edfb62e70ffb'; Url="$WB/20200301215844id_/https://www.khronos.org/registry/spir-v/specs/unified1/SPIRV.pdf" }
    @{ Path='khronos\GLSL.std.450-1.00-rev5.pdf';             Kind='pdf';  Sha256='5e0e217af3125f4c862b544818f16fdbb65d9090b93c48361958b47c4914fd5c'; Url='https://registry.khronos.org/SPIR-V/specs/1.0/GLSL.std.450.pdf' }
    @{ Path='khronos\vulkan-cts-1.1.6.3-README.md';           Kind='text'; Sha256='0d4b61866c4dba4d36d0d18fb624732673548e9e78328a4ba39ac8c127680cb5'; Url='https://raw.githubusercontent.com/KhronosGroup/VK-GL-CTS/vulkan-cts-1.1.6.3/external/vulkancts/README.md' }
    @{ Path='khronos\vulkan-cts-1.1.6.3-mustpass-vk-default.txt'; Kind='text'; Sha256='009149a690c227728a551830a7067a3676a4cadc2584f8cbbee525e575405336'; Url='https://raw.githubusercontent.com/KhronosGroup/VK-GL-CTS/vulkan-cts-1.1.6.3/external/vulkancts/mustpass/master/vk-default.txt' }

    # --- Misc ---
    @{ Path='misc\319946_g45-express-chipset-product-brief.pdf'; Kind='pdf'; Sha256='0db261cf900a83fa8acad0eef901fc7aaf278478b41fd98826cd8115c9d84293'; Url="$WB/20131126073234id_/http://www.intel.com/assets/pdf/prodbrief/319946.pdf" }
)

function Get-Sha256([string]$LiteralPath) {
    (Get-FileHash -LiteralPath $LiteralPath -Algorithm SHA256).Hash.ToLowerInvariant()
}

function Test-Payload([hashtable]$Entry, [string]$LiteralPath) {
    $len = (Get-Item -LiteralPath $LiteralPath).Length
    if ($len -lt 1024) { return "too small ($len bytes)" }
    $fs = [System.IO.File]::OpenRead($LiteralPath)
    try {
        $buf = [byte[]]::new([Math]::Min(4096, $len))
        [void]$fs.Read($buf, 0, $buf.Length)
    } finally { $fs.Dispose() }
    $head = [System.Text.Encoding]::ASCII.GetString($buf)
    switch ($Entry.Kind) {
        'pdf'  { if (-not $head.StartsWith('%PDF')) { return 'not a PDF (missing %PDF magic)' } }
        'text' { if ($head -match '(?i)<!doctype html|<html') { return 'looks like an HTML page, expected plain text' } }
        'html' {
            $all = [System.IO.File]::ReadAllText($LiteralPath)
            if ($all -notmatch [regex]::Escape($Entry.Expect)) { return "expected marker '$($Entry.Expect)' not found" }
        }
    }
    return $null
}

$stats = [ordered]@{ Verified = 0; Downloaded = 0; Failed = 0 }
$failures = [System.Collections.Generic.List[string]]::new()
$totalBytes = 0L

foreach ($e in $Files) {
    if ($e.Path -notlike $Only) { continue }
    $dest = Join-Path $RefRoot $e.Path
    $want = $e.Sha256.ToLowerInvariant()

    if (-not $Force -and (Test-Path -LiteralPath $dest)) {
        if ((Get-Sha256 $dest) -eq $want) {
            Write-Host "[ok]    $($e.Path)"
            $stats.Verified++
            $totalBytes += (Get-Item -LiteralPath $dest).Length
            continue
        }
        Write-Host "[stale] $($e.Path) (hash mismatch, re-downloading)"
    }

    New-Item -ItemType Directory -Force -Path (Split-Path -Parent $dest) | Out-Null
    $part = "$dest.part"
    Remove-Item -LiteralPath $part -Force -ErrorAction Ignore

    Write-Host "[get]   $($e.Path)"
    # x.org answers HTTP 418 to browser-like user agents, while some mirrors reject curl's
    # default one: try curl's own user agent first, then a browser-like one.
    foreach ($ua in @($null, $UserAgent)) {
        $uaArgs = if ($ua) { @('--user-agent', $ua) } else { @() }
        & curl.exe --silent --show-error --location --fail --compressed `
            --retry 3 --retry-delay 5 --connect-timeout 30 --max-time 900 `
            @uaArgs --output $part -- $e.Url
        if ($LASTEXITCODE -eq 0 -and (Test-Path -LiteralPath $part) -and -not (Test-Payload $e $part)) { break }
    }
    if ($LASTEXITCODE -ne 0 -or -not (Test-Path -LiteralPath $part)) {
        Remove-Item -LiteralPath $part -Force -ErrorAction Ignore
        $failures.Add("$($e.Path): curl exit $LASTEXITCODE <- $($e.Url)")
        $stats.Failed++
        continue
    }

    $problem = Test-Payload $e $part
    $got = Get-Sha256 $part
    if (-not $problem -and $got -ne $want) { $problem = "SHA256 mismatch: got $got, want $want" }
    if ($problem) {
        Remove-Item -LiteralPath $part -Force -ErrorAction Ignore
        $failures.Add("$($e.Path): $problem <- $($e.Url)")
        $stats.Failed++
        continue
    }

    Move-Item -LiteralPath $part -Destination $dest -Force
    $stats.Downloaded++
    $totalBytes += (Get-Item -LiteralPath $dest).Length
}

Write-Host ''
Write-Host ("Verified (already present): {0}   Downloaded: {1}   Failed: {2}   Total: {3:N1} MiB" -f `
    $stats.Verified, $stats.Downloaded, $stats.Failed, ($totalBytes / 1MB))
if ($failures.Count) {
    Write-Host 'Failures:'
    $failures | ForEach-Object { Write-Host "  $_" }
    exit 1
}
exit 0
