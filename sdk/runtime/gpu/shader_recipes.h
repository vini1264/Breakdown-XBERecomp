#pragma once
// Shader recipes: what each of the title's shaders is made from (a vertex program's microcode and the draw's input
// layout, or the fixed function's key; a pixel shader's PixelKey), kept in shadercache\<exe>_shader_recipes.bin the
// first time a shader is drawn. Unlike the compiled shaders, which are found by their source, a recipe outlives a
// change to shaders.cpp: at a start every recipe is made into its source again and compiled on the build threads, so
// places drawn before draw at once instead of compiling as they come; --build-shaders compiles them all for every
// renderer and exits.
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "gpu/backend_common.h"

namespace gpu::recipes {

enum Kind : uint8_t { kVertex = 1, kPixel = 2 };

// a draw's vertex shader, quad as the draw's DrawShaders::quad; its pixel shader
std::vector<uint8_t> Vertex(const VertexInputs& v, bool quad);
std::vector<uint8_t> Pixel(const PixelKey& k);
uint64_t Id(const std::vector<uint8_t>& recipe);
// kept for the next start, and the backend's source hash named by it (Direct3D 12's pipeline keys keep recipes)
void Note(const std::vector<uint8_t>& recipe, uint64_t source_hash);
uint64_t RecipeOf(uint64_t source_hash);  // 0 when no recipe made that source
const std::vector<uint8_t>* Find(uint64_t id);

// a recipe's kind and the source the backends register for it, false for one an older build wrote
bool Source(const std::vector<uint8_t>& recipe, Kind& kind, std::string& hlsl);

// every recipe kept: registered with reg(kind, hlsl) -> source hash, then compiled by compile(hash) on the build
// threads behind the draws' own; the count posted
size_t Warm(const std::function<uint64_t(Kind, std::string)>& reg, const std::function<void(uint64_t)>& compile,
            const std::function<void(std::function<void()>)>& post);

// --build-shaders: every recipe compiled for Direct3D 11 and 12 and for Vulkan, with a window showing how far
int BuildAll();

}  // namespace gpu::recipes
