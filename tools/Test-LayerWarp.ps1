[CmdletBinding()]
param([switch]$SkipMutants)
$ErrorActionPreference = 'Stop'
$repoRoot = Split-Path -Parent $PSScriptRoot
. (Join-Path $PSScriptRoot 'Enter-PortableBuildEnvironment.ps1')
$outputDirectory = Join-Path $repoRoot '../builds/GalaxyXR-Driver/build/layer-warp-test'
if (Test-Path -LiteralPath $outputDirectory) { Remove-Item -LiteralPath $outputDirectory -Recurse -Force }
New-Item -ItemType Directory -Path $outputDirectory -Force | Out-Null

# Pixel test on a WARP D3D11 device: the production FrameProcessor::ProcessEye
# runs the real vrlink_layer_ps.hlsl on a full view plus a same-sized foveal
# inset and the result is read back. Mutants prove it fails when inset
# processing is off, the view mapping is broken, the edge source is dropped or
# the processor stops keeping the full view's source.
$shaderRelative = 'GalaxyXRDriver/DriverFiles/resources/shaders/d3d11'
$shaderSource = Join-Path $repoRoot $shaderRelative
$processorPath = Join-Path $repoRoot 'GalaxyXRDriver/src/Driver/FrameProcessor.cpp'
$driverSource = Join-Path $repoRoot 'GalaxyXRDriver/src/Driver'
$testSource = Join-Path $repoRoot 'GalaxyXRDriver/tests/LayerWarpTest.cpp'
$headers = Join-Path $repoRoot 'ThirdParty/openvr/headers'
$jsonHeaders = Join-Path $repoRoot 'ThirdParty/json/include'

function New-ResourceTree([string]$name, [scriptblock]$editLayerShader) {
    $root = Join-Path $outputDirectory $name
    $directory = Join-Path $root 'shaders/d3d11'
    New-Item -ItemType Directory -Path $directory -Force | Out-Null
    Copy-Item -LiteralPath (Join-Path $shaderSource 'vrlink_fxaa_ps.hlsl') -Destination $directory
    $target = Join-Path $directory 'vrlink_layer_ps.hlsl'
    $text = [IO.File]::ReadAllText((Join-Path $shaderSource 'vrlink_layer_ps.hlsl'))
    if ($editLayerShader) { $text = & $editLayerShader $text }
    [IO.File]::WriteAllText($target, $text, [Text.UTF8Encoding]::new($false))
    return $root
}
function Replace-Once([string]$text, [string]$anchor, [string]$replacement, [string]$what) {
    if ([regex]::Matches($text, [regex]::Escape($anchor)).Count -ne 1) { throw "Mutation anchor for '$what' is missing or ambiguous; update the runner." }
    return $text.Replace($anchor, $replacement)
}

$production = New-ResourceTree 'res-production' $null
# The pre-change shader, byte for byte, from the PINNED commit that still holds
# it (v2.3.2-dev.1, before the foveal view mapping existed). HEAD would turn the
# comparison into a self-comparison after this work is committed. The script
# fails loudly when the commit is not in the clone (shallow CI checkout) or when
# what it reads is not the pre-change shader.
$baselineCommit = '4f733cabc0ce23c02682fcadb3b729586433ade4'
$head = Join-Path $outputDirectory 'res-baseline'
New-Item -ItemType Directory -Path (Join-Path $head 'shaders/d3d11') -Force | Out-Null
$headShader = Join-Path $head 'shaders/d3d11/vrlink_layer_ps.hlsl'
& git -C $repoRoot cat-file -e "$baselineCommit^{commit}" 2>$null
if ($LASTEXITCODE -ne 0) {
    throw "Baseline commit $baselineCommit is not in this clone (shallow checkout?). Fetch full history (git fetch --unshallow) or run where it exists; the single-layer comparison cannot be skipped."
}
& cmd.exe /c "git -C `"$repoRoot`" show ${baselineCommit}:$shaderRelative/vrlink_layer_ps.hlsl > `"$headShader`""
if ($LASTEXITCODE -ne 0 -or (Get-Item -LiteralPath $headShader).Length -lt 1000) { throw "Could not read the pre-change shader from $baselineCommit." }
$baselineText = [IO.File]::ReadAllText($headShader)
if ($baselineText -notmatch 'cbuffer Params' -or $baselineText -match 'viewScaleU|viewSrcSizeU') {
    throw "The shader read from $baselineCommit is not the pre-change shader (it already has the view mapping); the comparison would prove nothing."
}
Copy-Item -LiteralPath (Join-Path $shaderSource 'vrlink_fxaa_ps.hlsl') -Destination (Join-Path $head 'shaders/d3d11')

function Build-Test([string]$label, [string]$processorFile) {
    $directory = Join-Path $outputDirectory $label
    New-Item -ItemType Directory -Path $directory -Force | Out-Null
    $processorObject = Join-Path $directory 'FrameProcessor.obj'
    $testObject = Join-Path $directory 'LayerWarpTest.obj'
    $executable = Join-Path $directory 'LayerWarpTest.exe'
    & cl.exe /nologo /std:c++17 /EHsc /O2 /MT /Gy /c "/I$driverSource" "/I$headers" "/I$jsonHeaders" $processorFile "/Fo$processorObject" | Out-Host
    if ($LASTEXITCODE -ne 0) { throw "FrameProcessor compilation failed ($label): $LASTEXITCODE" }
    & cl.exe /nologo /std:c++17 /EHsc /O2 /MT /Gy "/I$headers" "/I$jsonHeaders" $testSource $processorObject "/Fo$testObject" "/Fe$executable" /link /OPT:REF | Out-Host
    if ($LASTEXITCODE -ne 0) { throw "LayerWarp test link failed ($label): $LASTEXITCODE" }
    return $executable
}
function Invoke-Test([string]$executable, [string[]]$arguments) {
    $previous = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    $output = & $executable @arguments 2>&1 | ForEach-Object { "$_" }
    $code = $LASTEXITCODE
    $ErrorActionPreference = $previous
    return [pscustomobject]@{ Code = $code; Output = ($output -join "`n") }
}

$executable = Build-Test 'production' $processorPath
$real = Invoke-Test $executable @($production, '--baseline', $head)
Write-Host $real.Output
if ($real.Code -eq 2) { throw 'LayerWarp could not set up the WARP device (exit 2); the test did not run.' }
if ($real.Code -ne 0) { throw "LayerWarp tests failed: $($real.Code)" }

if (-not $SkipMutants) {
    # Every mutant must FAIL CHECKS (exit 1). Exit 2 is a setup failure, not a catch.
    $mutants = @(
        @{ Name = 'inset-processing-disabled'; Resources = $production; Arguments = @('--no-inset'); Executable = $executable },
        @{ Name = 'view-mapping-broken'; Executable = $executable; Arguments = @()
           Resources = (New-ResourceTree 'res-badmap' { param($t) Replace-Once $t 'float2 vuv = uv * float2(viewScaleU, viewScaleV) + float2(viewOriginU, viewOriginV);' 'float2 vuv = uv;' 'view mapping' }) },
        @{ Name = 'edge-source-not-sampled'; Executable = $executable; Arguments = @()
           Resources = (New-ResourceTree 'res-noedge' { param($t) Replace-Once $t 'if(viewSrcSizeU > 0.0 && (' 'if(false && viewSrcSizeU > 0.0 && (' 'edge source' }) },
        # a change to full-view-only output (CAS tap spacing) must trip the HEAD comparison
        @{ Name = 'single-layer-output-changed'; Executable = $executable; Arguments = @('--baseline', $head)
           Resources = (New-ResourceTree 'res-cas' { param($t) Replace-Once $t 'float2 t = texelSize * float2(viewScaleU, viewScaleV) / boundsSize;' 'float2 t = texelSize * 2.0 / boundsSize;' 'CAS tap spacing' }) }
    )
    # the processor stops keeping the full view's source for the inset
    $mutantProcessor = Join-Path $outputDirectory 'FrameProcessor.mutant.cpp'
    $processorText = [IO.File]::ReadAllText($processorPath)
    $processorText = Replace-Once $processorText 'insetExpected = foveal != nullptr || expectInset;' 'insetExpected = false;' 'inset expected'
    [IO.File]::WriteAllText($mutantProcessor, $processorText, [Text.UTF8Encoding]::new($false))
    $mutants += @{ Name = 'full-view-source-not-kept'; Resources = $production; Arguments = @(); Executable = (Build-Test 'mutant-source-not-kept' $mutantProcessor) }
    # the inset reads the OTHER eye's kept full view
    $swapProcessor = Join-Path $outputDirectory 'FrameProcessor.swap.cpp'
    $swapText = Replace-Once ([IO.File]::ReadAllText($processorPath)) 'const ViewSource &vs = viewSource[eye];' 'const ViewSource &vs = viewSource[1 - eye];' 'eye swap'
    [IO.File]::WriteAllText($swapProcessor, $swapText, [Text.UTF8Encoding]::new($false))
    $mutants += @{ Name = 'eye-swapped-full-view-source'; Resources = $production; Arguments = @(); Executable = (Build-Test 'mutant-eye-swap' $swapProcessor) }
    # the inset sharing one non-array texture between the eyes is no longer rejected
    $sharedProcessor = Join-Path $outputDirectory 'FrameProcessor.shared.cpp'
    $sharedText = Replace-Once ([IO.File]::ReadAllText($processorPath)) 'if(role == gxr::layers::LayerRole::Foveal && left && left == right && leftSlices < 2){' 'if(false && role == gxr::layers::LayerRole::Foveal && left && left == right && leftSlices < 2){' 'shared inset texture'
    [IO.File]::WriteAllText($sharedProcessor, $sharedText, [Text.UTF8Encoding]::new($false))
    $mutants += @{ Name = 'shared-inset-texture-not-rejected'; Resources = $production; Arguments = @(); Executable = (Build-Test 'mutant-shared-inset' $sharedProcessor) }
    foreach ($mutant in $mutants) {
        $result = Invoke-Test $mutant.Executable (@($mutant.Resources) + $mutant.Arguments)
        $failed = ([regex]::Matches($result.Output, 'FAIL:')).Count
        if ($result.Code -ne 1 -or $failed -eq 0) { throw "Mutant '$($mutant.Name)' survived (exit $($result.Code), $failed failing checks): the test did not notice." }
        Write-Host "Mutant '$($mutant.Name)' rejected ($failed failing checks)."
    }
}
Write-Host "Artifacts: $outputDirectory"
