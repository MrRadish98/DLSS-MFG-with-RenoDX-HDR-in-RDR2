# Regenerates src/shaders/copy_inputs_spv.h from shaders/copy_inputs.comp (Windows).
# Needs glslangValidator from the Vulkan SDK on PATH and Python 3.
$ErrorActionPreference = "Stop"
Set-Location (Join-Path $PSScriptRoot "..")
New-Item -ItemType Directory -Force build/shaders, src/shaders | Out-Null
glslangValidator -V --target-env vulkan1.1 -o build/shaders/copy_inputs.spv shaders/copy_inputs.comp
python scripts/spv_to_header.py build/shaders/copy_inputs.spv src/shaders/copy_inputs_spv.h k_copy_inputs_spv
Write-Host "wrote src/shaders/copy_inputs_spv.h"
