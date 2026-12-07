// Upscaling's MIP bias (game profile "Sharper textures"): a game rendering at a lower render scale
// picks coarser mip levels for its textures, as its pixels are larger, and no upscaler brings that
// detail back. A negative bias of log2(render scale) makes it pick the levels of the full render
// size. After vrperfkit (Holger Frydrych, MIT), which swaps D3D11 samplers as the game binds them.
//
// D3D11 (here): ID3D11DeviceContext::PSSetSamplers binds copies of the game's samplers with the
// bias, so a changed value shows at once. D3D12 (here): ID3D12Device::CreateSampler and the static
// samplers of ID3D12Device::CreateRootSignature, from then on. Vulkan: vkCreateSampler
// (foveation_vulkan.cpp).

#include "foveation_internal.h"

#include <d3d11.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <atomic>
#include <unordered_map>
#include <vector>

#include "MinHook.h"

using Microsoft::WRL::ComPtr;

bool fov::MipBiasWanted(bool anisotropic, float maxAnisotropy, float bias, float minLod, float maxLod, bool comparison) {
    return anisotropic && maxAnisotropy > 1.f && bias == 0.f && maxLod > minLod && !comparison;
}

using namespace fov;

namespace {

// D3D11_FILTER and D3D12_FILTER share their bits: anisotropic, and the reductions (comparison,
// minimum, maximum) that shadow maps and the like use.
constexpr UINT kFilterAnisotropic = 0x40;
constexpr UINT kFilterReductions = 0x180;

bool Hook(void* target, void* detour, void** original, const char* name) {
    const MH_STATUS created = MH_CreateHook(target, detour, original);
    if (created == MH_ERROR_ALREADY_CREATED) {
        return true; // the same function as one hooked already (a deferred context sharing it)
    }
    if (created != MH_OK || MH_EnableHook(target) != MH_OK) {
        Log("MIP bias: cannot hook %s (%d)\n", name, int(created));
        return false;
    }
    return true;
}

void* VtableEntry(void* object, int index) {
    return (*reinterpret_cast<void***>(object))[index];
}

// --- D3D11 ---

constexpr int kContextPSSetSamplers = 10;

using PSSetSamplersFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11SamplerState* const*);
PSSetSamplersFn o_psSetSamplers = nullptr;
PSSetSamplersFn o_psSetSamplersDeferred = nullptr;

std::atomic<bool> g_installed11 { false };
std::atomic<float> g_bias11 { 0.f };
// Per sampler the game bound: its copy with the bias, or nullptr where it stays as it is (not one
// for the bias, or one of the copies). Both are referenced while in the map, so that no address
// comes back for another sampler meanwhile. Deferred contexts bind on the game's worker threads.
SRWLOCK g_lock11 = SRWLOCK_INIT;
std::unordered_map<ID3D11SamplerState*, ID3D11SamplerState*> g_copies11;
float g_copiesBias = 0.f;
int g_biased11 = 0, g_kept11 = 0;

// Under the exclusive lock.
void ClearCopies() {
    for (auto& entry : g_copies11) {
        entry.first->Release();
        if (entry.second != nullptr) {
            entry.second->Release();
        }
    }
    g_copies11.clear();
    g_biased11 = g_kept11 = 0;
}

// Under the exclusive lock: the entry for a sampler not in the map yet.
std::unordered_map<ID3D11SamplerState*, ID3D11SamplerState*>::iterator AddCopy(ID3D11SamplerState* sampler, float bias) {
    sampler->AddRef();
    D3D11_SAMPLER_DESC desc;
    sampler->GetDesc(&desc);
    ID3D11SamplerState* copy = nullptr;
    if (MipBiasWanted((desc.Filter & kFilterAnisotropic) != 0, float(desc.MaxAnisotropy), desc.MipLODBias, desc.MinLOD, desc.MaxLOD,
                      (desc.Filter & kFilterReductions) != 0)) {
        ComPtr<ID3D11Device> device;
        sampler->GetDevice(&device);
        desc.MipLODBias = bias;
        if (FAILED(device->CreateSamplerState(&desc, &copy))) {
            copy = nullptr;
        }
    }
    const auto it = g_copies11.emplace(sampler, copy).first;
    if (copy == nullptr) {
        g_kept11++;
        return it;
    }
    g_biased11++;
    // The copy bound again (a game reading its samplers back) stays as it is.
    if (copy != sampler && g_copies11.find(copy) == g_copies11.end()) {
        copy->AddRef();
        g_copies11.emplace(copy, nullptr);
    }
    if (g_biased11 <= 4 || g_biased11 % 64 == 0) {
        Log("MIP bias: D3D11 sampler %p (anisotropic %ux) bound with bias %.2f; %d samplers so far, %d left as they are\n", (void*)sampler,
            desc.MaxAnisotropy, bias, g_biased11, g_kept11);
    }
    return it;
}

// The samplers to bind instead (out), when any of them is swapped.
bool SwapSamplers(UINT count, ID3D11SamplerState* const* in, ID3D11SamplerState** out) {
    const float bias = g_bias11.load(std::memory_order_relaxed);
    if (bias == 0.f || in == nullptr || count == 0 || count > D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT) {
        return false;
    }
    bool swapped = false, missing = false;
    AcquireSRWLockShared(&g_lock11);
    if (g_copiesBias != bias) {
        missing = true;
    } else {
        for (UINT i = 0; i < count && !missing; i++) {
            out[i] = in[i];
            if (in[i] == nullptr) {
                continue;
            }
            const auto it = g_copies11.find(in[i]);
            if (it == g_copies11.end()) {
                missing = true;
            } else if (it->second != nullptr) {
                out[i] = it->second;
                swapped = true;
            }
        }
    }
    ReleaseSRWLockShared(&g_lock11);
    if (!missing) {
        return swapped;
    }
    AcquireSRWLockExclusive(&g_lock11);
    if (g_copiesBias != bias) {
        // A new value: new copies from now on (the old ones go once no context holds them).
        ClearCopies();
        g_copiesBias = bias;
    }
    swapped = false;
    for (UINT i = 0; i < count; i++) {
        out[i] = in[i];
        if (in[i] == nullptr) {
            continue;
        }
        auto it = g_copies11.find(in[i]);
        if (it == g_copies11.end()) {
            it = AddCopy(in[i], bias);
        }
        if (it->second != nullptr) {
            out[i] = it->second;
            swapped = true;
        }
    }
    ReleaseSRWLockExclusive(&g_lock11);
    return swapped;
}

void STDMETHODCALLTYPE Hook_PSSetSamplers(ID3D11DeviceContext* self, UINT start, UINT count, ID3D11SamplerState* const* samplers) {
    ID3D11SamplerState* swapped[D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT];
    o_psSetSamplers(self, start, count, SwapSamplers(count, samplers, swapped) ? swapped : samplers);
}

void STDMETHODCALLTYPE Hook_PSSetSamplersDeferred(ID3D11DeviceContext* self, UINT start, UINT count, ID3D11SamplerState* const* samplers) {
    ID3D11SamplerState* swapped[D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT];
    o_psSetSamplersDeferred(self, start, count, SwapSamplers(count, samplers, swapped) ? swapped : samplers);
}

// --- D3D12 ---

constexpr int kDeviceCreateRootSignature = 16;
constexpr int kDeviceCreateSampler = 22;

using CreateSamplerFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_SAMPLER_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using CreateRootSignatureFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, const void*, SIZE_T, REFIID, void**);
CreateSamplerFn o_createSampler12 = nullptr;
CreateRootSignatureFn o_createRootSignature = nullptr;
PFN_D3D12_CREATE_VERSIONED_ROOT_SIGNATURE_DESERIALIZER g_deserialize = nullptr;
PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE g_serialize = nullptr;
std::atomic<int> g_biased12 { 0 };

template <typename Desc>
bool Wanted12(const Desc& d) {
    return MipBiasWanted((d.Filter & kFilterAnisotropic) != 0, float(d.MaxAnisotropy), d.MipLODBias, d.MinLOD, d.MaxLOD,
                         (d.Filter & kFilterReductions) != 0);
}

void LogBiased12(const char* what, float bias) {
    const int n = ++g_biased12;
    if (n <= 4 || n % 64 == 0) {
        Log("MIP bias: D3D12 %s with bias %.2f (%d so far)\n", what, bias, n);
    }
}

void STDMETHODCALLTYPE Hook_CreateSampler12(ID3D12Device* self, const D3D12_SAMPLER_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE handle) {
    const float bias = desc != nullptr ? MipBias() : 0.f;
    if (bias != 0.f && Wanted12(*desc)) {
        D3D12_SAMPLER_DESC copy = *desc;
        copy.MipLODBias = bias;
        LogBiased12("sampler", bias);
        o_createSampler12(self, &copy, handle);
        return;
    }
    o_createSampler12(self, desc, handle);
}

// The static samplers of a root signature with the bias: count of them changed.
template <typename Sampler>
int BiasStatic(std::vector<Sampler>& samplers, const Sampler* from, UINT count, float bias) {
    samplers.assign(from, from + count);
    int changed = 0;
    for (Sampler& s : samplers) {
        if (Wanted12(s)) {
            s.MipLODBias = bias;
            changed++;
        }
    }
    return changed;
}

HRESULT STDMETHODCALLTYPE Hook_CreateRootSignature(ID3D12Device* self, UINT nodeMask, const void* blob, SIZE_T size, REFIID riid, void** out) {
    const float bias = blob != nullptr ? MipBias() : 0.f;
    ComPtr<ID3D12VersionedRootSignatureDeserializer> deserializer;
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* desc = nullptr;
    if (bias != 0.f && g_deserialize != nullptr && g_serialize != nullptr && SUCCEEDED(g_deserialize(blob, size, IID_PPV_ARGS(&deserializer)))) {
        desc = deserializer->GetUnconvertedRootSignatureDesc();
    }
    if (desc == nullptr) {
        return o_createRootSignature(self, nodeMask, blob, size, riid, out);
    }
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC copy = *desc;
    std::vector<D3D12_STATIC_SAMPLER_DESC> samplers;
    std::vector<D3D12_STATIC_SAMPLER_DESC1> samplers1;
    int changed = 0;
    switch (desc->Version) {
    case D3D_ROOT_SIGNATURE_VERSION_1_0:
        changed = BiasStatic(samplers, desc->Desc_1_0.pStaticSamplers, desc->Desc_1_0.NumStaticSamplers, bias);
        copy.Desc_1_0.pStaticSamplers = samplers.data();
        break;
    case D3D_ROOT_SIGNATURE_VERSION_1_1:
        changed = BiasStatic(samplers, desc->Desc_1_1.pStaticSamplers, desc->Desc_1_1.NumStaticSamplers, bias);
        copy.Desc_1_1.pStaticSamplers = samplers.data();
        break;
    case D3D_ROOT_SIGNATURE_VERSION_1_2:
        changed = BiasStatic(samplers1, desc->Desc_1_2.pStaticSamplers, desc->Desc_1_2.NumStaticSamplers, bias);
        copy.Desc_1_2.pStaticSamplers = samplers1.data();
        break;
    default:
        break;
    }
    ComPtr<ID3DBlob> serialized, errors;
    if (changed == 0 || FAILED(g_serialize(&copy, &serialized, &errors))) {
        return o_createRootSignature(self, nodeMask, blob, size, riid, out);
    }
    const HRESULT result = o_createRootSignature(self, nodeMask, serialized->GetBufferPointer(), serialized->GetBufferSize(), riid, out);
    if (FAILED(result)) {
        Log("MIP bias: D3D12 root signature with the bias refused (0x%08lx), created as the game asked\n", (unsigned long)result);
        return o_createRootSignature(self, nodeMask, blob, size, riid, out);
    }
    LogBiased12(changed == 1 ? "root signature, 1 static sampler" : "root signature, static samplers", bias);
    return result;
}

} // namespace

void fov::D3d11MipBiasInstall(ID3D11Device* device) {
    static std::once_flag once;
    std::call_once(once, [device] {
        ComPtr<ID3D11DeviceContext> immediate;
        device->GetImmediateContext(&immediate);
        if (!Hook(VtableEntry(immediate.Get(), kContextPSSetSamplers), (void*)&Hook_PSSetSamplers, (void**)&o_psSetSamplers, "PSSetSamplers")) {
            return;
        }
        // Deferred contexts have methods of their own in the D3D11 runtime.
        ComPtr<ID3D11DeviceContext> deferred;
        if (SUCCEEDED(device->CreateDeferredContext(0, &deferred))) {
            Hook(VtableEntry(deferred.Get(), kContextPSSetSamplers), (void*)&Hook_PSSetSamplersDeferred, (void**)&o_psSetSamplersDeferred,
                 "PSSetSamplers (deferred)");
        }
        g_bias11 = MipBias();
        g_installed11 = true;
        Log("MIP bias: D3D11 samplers hooked, bias now %.2f\n", g_bias11.load());
    });
}

void fov::D3d11MipBiasRefresh() {
    if (!g_installed11) {
        return;
    }
    const float bias = MipBias();
    if (bias != g_bias11.exchange(bias)) {
        Log("MIP bias: now %.2f\n", bias);
    }
}

void fov::D3d12MipBiasInstall(ID3D12Device* device) {
    static std::once_flag once;
    std::call_once(once, [device] {
        HMODULE d3d12 = GetModuleHandleW(L"d3d12.dll");
        if (d3d12 != nullptr) {
            g_deserialize = reinterpret_cast<PFN_D3D12_CREATE_VERSIONED_ROOT_SIGNATURE_DESERIALIZER>(
                GetProcAddress(d3d12, "D3D12CreateVersionedRootSignatureDeserializer")
            );
            g_serialize = reinterpret_cast<PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE>(GetProcAddress(d3d12, "D3D12SerializeVersionedRootSignature"));
        }
        const bool samplers = Hook(VtableEntry(device, kDeviceCreateSampler), (void*)&Hook_CreateSampler12, (void**)&o_createSampler12, "CreateSampler");
        const bool roots = g_deserialize != nullptr && g_serialize != nullptr
            && Hook(VtableEntry(device, kDeviceCreateRootSignature), (void*)&Hook_CreateRootSignature, (void**)&o_createRootSignature,
                    "CreateRootSignature");
        Log("MIP bias: D3D12 samplers %s, root signatures %s, bias now %.2f\n", samplers ? "hooked" : "NOT hooked", roots ? "hooked" : "NOT hooked",
            MipBias());
    });
}
