#!/usr/bin/env bash
# Regenerates src/shaders/copy_inputs_spv.h from shaders/copy_inputs.comp.
# Needs glslangValidator (Vulkan SDK, or `apt install glslang-tools`) and python3.
set -euo pipefail
cd "$(dirname "$0")/.."
mkdir -p build/shaders src/shaders
glslangValidator -V --target-env vulkan1.1 -o build/shaders/copy_inputs.spv shaders/copy_inputs.comp
python3 scripts/spv_to_header.py build/shaders/copy_inputs.spv src/shaders/copy_inputs_spv.h k_copy_inputs_spv
echo "wrote src/shaders/copy_inputs_spv.h"
