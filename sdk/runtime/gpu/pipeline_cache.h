#pragma once
#include <cstdint>
#include <functional>
#include <vector>

#include <d3d12.h>
#include <wrl/client.h>

// Shaders and pipelines kept on disk between runs. The title's shaders are made from draw time state, so the first
// draw of each one compiles HLSL and has the driver build a pipeline, which takes milliseconds on the render thread;
// what this PC has built before is read back instead. Adapted from the Splinter Cell Double Agent recomp's cache.
namespace gpu::cache {

// shadercache\ beside the exe; root: a hash of the root signature every pipeline is made with
void Open(ID3D12Device* dev, uint64_t root);
// the compiled shaders and the pipeline keys alone, which Open opens too: what Direct3D 11 keeps. Once a run: a
// renderer swapped in finds them open
void OpenShaderFiles();
// Direct3D 12 lets its device go (another renderer swapped in, or a lost GPU): the pipeline library is saved and
// dropped, so a later Open makes it again for its own device. No build job of that renderer may still run.
void Close();

// compiled bytecode by source hash; check, a second hash of the source, turns a key collision into a miss
Microsoft::WRL::ComPtr<ID3DBlob> FindShader(uint64_t key, uint64_t check);
void AddShader(uint64_t key, uint64_t check, ID3DBlob* code);

// a pipeline from the driver's library by the caller's key for its description, else made and stored
Microsoft::WRL::ComPtr<ID3D12PipelineState> BuildPipeline(ID3D12Device* dev, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& d,
                                                          uint64_t key);

// each frame: the library is written on a build thread a few seconds after the last new pipeline
void SaveWhenIdle();

// the pipelines this executable drew before, as the backend described them, so a new start builds them before they
// are drawn; Take hands over those read at Open, once
std::vector<std::vector<uint8_t>> TakePipelineKeys();
void AddPipelineKey(const void* key, size_t size);

// the recipes of every shader this executable drew before (shader_recipes.h) and since, kept on disk as they come
std::vector<std::vector<uint8_t>> Recipes();
void AddRecipe(const void* recipe, size_t size);

// runs job on a build thread; ahead: before the jobs already waiting
void Post(std::function<void()> job, bool ahead = false);

}  // namespace gpu::cache
