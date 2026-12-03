[CmdletBinding()]
param([switch]$UseCurrentEnvironment)
$ErrorActionPreference = 'Stop'
$repoRoot = Split-Path -Parent $PSScriptRoot
if (-not $UseCurrentEnvironment) { . (Join-Path $PSScriptRoot 'Enter-PortableBuildEnvironment.ps1') }
$outputDirectory = Join-Path $repoRoot '../builds/GalaxyXR-Driver/build/nvenc-abi-test'
New-Item -ItemType Directory -Path $outputDirectory -Force | Out-Null
$outputDirectory = (Resolve-Path $outputDirectory).Path
$abi = Join-Path $repoRoot 'GalaxyXRDriver/tests/nvenc-abi'
$driverSource = Join-Path $repoRoot 'GalaxyXRDriver/src/Driver'
$headers = Join-Path $repoRoot 'ThirdParty/openvr/headers'
$executable = Join-Path $outputDirectory 'NvencAbiTest.exe'

# Structs the tap retags in place (version word only), copies back (lock
# bitstream) or reads through pointers; the field lists are parsed from the real
# 11.1 header so a new member cannot be skipped by a hand-kept list.
$structs = @(
  'NV_ENC_CAPS_PARAM', 'NV_ENC_ENCODE_OUT_PARAMS', 'NV_ENC_CREATE_INPUT_BUFFER', 'NV_ENC_CREATE_BITSTREAM_BUFFER',
  'NV_ENC_MVECTOR', 'NV_ENC_H264_MV_DATA', 'NV_ENC_HEVC_MV_DATA', 'NV_ENC_CREATE_MV_BUFFER', 'NV_ENC_QP',
  'NV_ENC_CONFIG_H264_VUI_PARAMETERS', 'NVENC_EXTERNAL_ME_HINT_COUNTS_PER_BLOCKTYPE', 'NVENC_EXTERNAL_ME_HINT',
  'NV_ENC_CONFIG_H264', 'NV_ENC_CONFIG_HEVC', 'NV_ENC_CONFIG_H264_MEONLY', 'NV_ENC_CONFIG_HEVC_MEONLY',
  'NV_ENC_CODEC_CONFIG', 'NV_ENC_CONFIG', 'NV_ENC_INITIALIZE_PARAMS', 'NV_ENC_RECONFIGURE_PARAMS',
  'NV_ENC_PRESET_CONFIG', 'NV_ENC_PIC_PARAMS_MVC', 'NV_ENC_PIC_PARAMS_H264_EXT', 'NV_ENC_SEI_PAYLOAD',
  'NV_ENC_PIC_PARAMS_H264', 'NV_ENC_PIC_PARAMS_HEVC', 'NV_ENC_CODEC_PIC_PARAMS', 'NV_ENC_PIC_PARAMS',
  'NV_ENC_MEONLY_PARAMS', 'NV_ENC_LOCK_BITSTREAM', 'NV_ENC_LOCK_INPUT_BUFFER', 'NV_ENC_MAP_INPUT_RESOURCE',
  'NV_ENC_INPUT_RESOURCE_OPENGL_TEX', 'NV_ENC_FENCE_POINT_D3D12', 'NV_ENC_INPUT_RESOURCE_D3D12',
  'NV_ENC_OUTPUT_RESOURCE_D3D12', 'NV_ENC_REGISTER_RESOURCE', 'NV_ENC_STAT', 'NV_ENC_SEQUENCE_PARAM_PAYLOAD',
  'NV_ENC_EVENT_PARAMS', 'NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS'
)
& node (Join-Path $abi 'generate-abi-fields.cjs') (Join-Path $abi 'nvEncodeAPI11.h') (Join-Path $outputDirectory 'abi-fields-11.inc') @structs
if ($LASTEXITCODE -ne 0) { throw "NVENC ABI field generation (11.1) failed: $LASTEXITCODE" }
# The 12.1 list is parsed from the 12.1 header: a member that exists only in
# 11.1 then shows up as a reported MISSING field instead of a compile error.
& node (Join-Path $abi 'generate-abi-fields.cjs') (Join-Path $abi 'nvEncodeAPI12.h') (Join-Path $outputDirectory 'abi-fields-12.inc') @structs 'NV_ENC_PIC_PARAMS_AV1' 'NV_ENC_TIME_CODE' 'NV_ENC_FILM_GRAIN_PARAMS_AV1' 'NVENC_EXTERNAL_ME_SB_HINT'
if ($LASTEXITCODE -ne 0) { throw "NVENC ABI field generation (12.1) failed: $LASTEXITCODE" }

# One translation unit per header era: both define the same NVENC names.
foreach ($era in 11, 12) {
  & cl.exe /nologo /std:c++17 /EHsc /O1 /MT /c "/DABI_ERA=$era" "/I$abi" "/I$outputDirectory" (Join-Path $abi 'AbiProbe.cpp') "/Fo$(Join-Path $outputDirectory "AbiProbe$era.obj")"
  if ($LASTEXITCODE -ne 0) { throw "NVENC ABI probe $era.1 compilation failed: $LASTEXITCODE" }
}
& cl.exe /nologo /std:c++17 /EHsc /O1 /MT "/I$abi" "/I$driverSource" "/I$headers" (Join-Path $abi 'NvencAbiTest.cpp') (Join-Path $outputDirectory 'AbiProbe11.obj') (Join-Path $outputDirectory 'AbiProbe12.obj') "/Fo$(Join-Path $outputDirectory 'NvencAbiTest.obj')" "/Fe$executable"
if ($LASTEXITCODE -ne 0) { throw "NVENC ABI test compilation failed: $LASTEXITCODE" }
& $executable
if ($LASTEXITCODE -ne 0) { throw "NVENC ABI tests failed: $LASTEXITCODE" }
Write-Host "Artifacts: $outputDirectory"
