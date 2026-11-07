// Path tracing, stage 0: the game's D3D12 state objects recorded natively (rt_capture.hpp).
// SPDX-License-Identifier: MIT

// The C interface of d3d12.h, so the vtable layout (ID3D12Device5Vtbl) gives the slot of CreateStateObject.
#define CINTERFACE
#include <windows.h>
#include <d3d12.h>

#include "rt_capture.hpp"

#include <cstddef>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace p3rdlss::rtcapture {
namespace {

// A deep copy of one sub-object.
struct Sub {
  D3D12_STATE_SUBOBJECT_TYPE type = D3D12_STATE_SUBOBJECT_TYPE_MAX_VALID;
  D3D12_STATE_OBJECT_FLAGS flags = D3D12_STATE_OBJECT_FLAG_NONE;  // STATE_OBJECT_CONFIG
  ID3D12RootSignature* root_signature = nullptr;                  // GLOBAL_ / LOCAL_ROOT_SIGNATURE
  UINT node_mask = 0;                                              // NODE_MASK
  std::vector<uint8_t> code;                                       // DXIL_LIBRARY (pipelines only)
  std::vector<std::wstring> names;      // DXIL_LIBRARY / EXISTING_COLLECTION exports, association exports
  std::vector<std::wstring> renames;    // DXIL_LIBRARY / EXISTING_COLLECTION: ExportToRename ("" for none)
  std::vector<D3D12_EXPORT_FLAGS> export_flags;
  ID3D12StateObject* collection = nullptr;  // EXISTING_COLLECTION
  int target = -1;                          // SUBOBJECT_TO_EXPORTS_ASSOCIATION: index of the associated sub-object
  std::wstring target_name;                 // DXIL_SUBOBJECT_TO_EXPORTS_ASSOCIATION
  D3D12_RAYTRACING_SHADER_CONFIG shader_config = {};
  D3D12_RAYTRACING_PIPELINE_CONFIG pipeline_config = {};
  D3D12_RAYTRACING_PIPELINE_CONFIG1 pipeline_config1 = {};
  D3D12_HIT_GROUP_TYPE hit_type = D3D12_HIT_GROUP_TYPE_TRIANGLES;
  std::wstring hit_name, any_hit, closest_hit, intersection;  // HIT_GROUP
};

struct Info {
  D3D12_STATE_OBJECT_TYPE type = D3D12_STATE_OBJECT_TYPE_COLLECTION;
  std::vector<Sub> subs;
  uint64_t serial = 0;
  bool complete = true;  // every sub-object type was understood
  void* parent = nullptr;  // AddToStateObject: the state object this one was grown from (its subs are the addition)
};

using CreateStateObjectFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device5*, const D3D12_STATE_OBJECT_DESC*, REFIID,
                                                        void**);
using AddToStateObjectFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device7*, const D3D12_STATE_OBJECT_DESC*,
                                                       ID3D12StateObject*, REFIID, void**);

std::mutex g_mutex;
std::unordered_map<void*, Info> g_infos;  // by ID3D12StateObject*
CreateStateObjectFn g_original = nullptr;
void** g_slot = nullptr;
void* g_hook = nullptr;
AddToStateObjectFn g_original_add = nullptr;
void** g_slot_add = nullptr;
void* g_hook_add = nullptr;

// The game's shader-visible view heaps, each grown by kReserved descriptors at its end that the game never uses: the
// material hit shaders' local descriptor tables index the game's heap, so our rays run with it bound and our own
// descriptors live in that block.
constexpr UINT kReserved = 1024;
constexpr UINT kMinGameHeap = 4096;  // smaller shader-visible heaps are left alone
using CreateDescriptorHeapFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID,
                                                           void**);
CreateDescriptorHeapFn g_original_heap = nullptr;
void** g_slot_heap = nullptr;
void* g_hook_heap = nullptr;
std::vector<GrownHeap> g_heaps;

// SetDescriptorHeaps (ID3D12GraphicsCommandList, the D3D12 runtime's vtable that every command list shares): the heaps
// each command list bound last. Unreal binds a ray tracing shader table's own view and sampler heap right before its
// DispatchRays, and the sampler heap shows in no descriptor table the add-on can see.
using SetDescriptorHeapsFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, ID3D12DescriptorHeap* const*);
SetDescriptorHeapsFn g_original_set_heaps = nullptr;
void** g_slot_set_heaps = nullptr;
void* g_hook_set_heaps = nullptr;
std::mutex g_bound_mutex;
std::unordered_map<void*, std::pair<void*, void*>> g_bound;  // by native command list: the heaps as given

std::function<void(const std::string&)> g_write;
uint64_t g_serial = 0;
thread_local bool g_ours = false;  // our own CreateStateObject calls are not recorded

std::string Narrow(const std::wstring& s) {
  std::string out;
  out.reserve(s.size());
  for (wchar_t c : s) out += c < 128 ? static_cast<char>(c) : '?';
  return out;
}

std::wstring Copy(LPCWSTR s) { return s != nullptr ? std::wstring(s) : std::wstring(); }

const char* TypeName(D3D12_STATE_SUBOBJECT_TYPE type) {
  switch (type) {
    case D3D12_STATE_SUBOBJECT_TYPE_STATE_OBJECT_CONFIG: return "state object config";
    case D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE: return "global root signature";
    case D3D12_STATE_SUBOBJECT_TYPE_LOCAL_ROOT_SIGNATURE: return "local root signature";
    case D3D12_STATE_SUBOBJECT_TYPE_NODE_MASK: return "node mask";
    case D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY: return "library";
    case D3D12_STATE_SUBOBJECT_TYPE_EXISTING_COLLECTION: return "existing collection";
    case D3D12_STATE_SUBOBJECT_TYPE_SUBOBJECT_TO_EXPORTS_ASSOCIATION: return "association";
    case D3D12_STATE_SUBOBJECT_TYPE_DXIL_SUBOBJECT_TO_EXPORTS_ASSOCIATION: return "DXIL association";
    case D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG: return "shader config";
    case D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG: return "pipeline config";
    case D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP: return "hit group";
    case D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG1: return "pipeline config 1";
    default: return "unknown";
  }
}

void CopyExports(UINT count, const D3D12_EXPORT_DESC* exports, Sub* sub) {
  for (UINT i = 0; i < count && exports != nullptr; ++i) {
    sub->names.push_back(Copy(exports[i].Name));
    sub->renames.push_back(Copy(exports[i].ExportToRename));
    sub->export_flags.push_back(exports[i].Flags);
  }
}

Info Record(const D3D12_STATE_OBJECT_DESC& desc) {
  Info info;
  info.type = desc.Type;
  info.subs.resize(desc.NumSubobjects);
  for (UINT i = 0; i < desc.NumSubobjects; ++i) {
    const D3D12_STATE_SUBOBJECT& s = desc.pSubobjects[i];
    Sub& out = info.subs[i];
    out.type = s.Type;
    switch (s.Type) {
      case D3D12_STATE_SUBOBJECT_TYPE_STATE_OBJECT_CONFIG:
        out.flags = static_cast<const D3D12_STATE_OBJECT_CONFIG*>(s.pDesc)->Flags;
        break;
      case D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE:
        out.root_signature = static_cast<const D3D12_GLOBAL_ROOT_SIGNATURE*>(s.pDesc)->pGlobalRootSignature;
        break;
      case D3D12_STATE_SUBOBJECT_TYPE_LOCAL_ROOT_SIGNATURE:
        out.root_signature = static_cast<const D3D12_LOCAL_ROOT_SIGNATURE*>(s.pDesc)->pLocalRootSignature;
        break;
      case D3D12_STATE_SUBOBJECT_TYPE_NODE_MASK:
        out.node_mask = static_cast<const D3D12_NODE_MASK*>(s.pDesc)->NodeMask;
        break;
      case D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY: {
        const auto* d = static_cast<const D3D12_DXIL_LIBRARY_DESC*>(s.pDesc);
        if (desc.Type == D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE && d->DXILLibrary.pShaderBytecode != nullptr) {
          const auto* code = static_cast<const uint8_t*>(d->DXILLibrary.pShaderBytecode);
          out.code.assign(code, code + d->DXILLibrary.BytecodeLength);
        }
        CopyExports(d->NumExports, d->pExports, &out);
        break;
      }
      case D3D12_STATE_SUBOBJECT_TYPE_EXISTING_COLLECTION: {
        const auto* d = static_cast<const D3D12_EXISTING_COLLECTION_DESC*>(s.pDesc);
        out.collection = d->pExistingCollection;
        CopyExports(d->NumExports, d->pExports, &out);
        break;
      }
      case D3D12_STATE_SUBOBJECT_TYPE_SUBOBJECT_TO_EXPORTS_ASSOCIATION: {
        const auto* d = static_cast<const D3D12_SUBOBJECT_TO_EXPORTS_ASSOCIATION*>(s.pDesc);
        if (d->pSubobjectToAssociate >= desc.pSubobjects &&
            d->pSubobjectToAssociate < desc.pSubobjects + desc.NumSubobjects)
          out.target = static_cast<int>(d->pSubobjectToAssociate - desc.pSubobjects);
        else
          info.complete = false;
        for (UINT k = 0; k < d->NumExports && d->pExports != nullptr; ++k) out.names.push_back(Copy(d->pExports[k]));
        break;
      }
      case D3D12_STATE_SUBOBJECT_TYPE_DXIL_SUBOBJECT_TO_EXPORTS_ASSOCIATION: {
        const auto* d = static_cast<const D3D12_DXIL_SUBOBJECT_TO_EXPORTS_ASSOCIATION*>(s.pDesc);
        out.target_name = Copy(d->SubobjectToAssociate);
        for (UINT k = 0; k < d->NumExports && d->pExports != nullptr; ++k) out.names.push_back(Copy(d->pExports[k]));
        break;
      }
      case D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG:
        out.shader_config = *static_cast<const D3D12_RAYTRACING_SHADER_CONFIG*>(s.pDesc);
        break;
      case D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG:
        out.pipeline_config = *static_cast<const D3D12_RAYTRACING_PIPELINE_CONFIG*>(s.pDesc);
        break;
      case D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG1:
        out.pipeline_config1 = *static_cast<const D3D12_RAYTRACING_PIPELINE_CONFIG1*>(s.pDesc);
        break;
      case D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP: {
        const auto* d = static_cast<const D3D12_HIT_GROUP_DESC*>(s.pDesc);
        out.hit_type = d->Type;
        out.hit_name = Copy(d->HitGroupExport);
        out.any_hit = Copy(d->AnyHitShaderImport);
        out.closest_hit = Copy(d->ClosestHitShaderImport);
        out.intersection = Copy(d->IntersectionShaderImport);
        break;
      }
      default:
        info.complete = false;
        break;
    }
  }
  return info;
}

std::string Describe(const void* object, const Info& info) {
  std::string text;
  char line[512];
  std::snprintf(line, sizeof(line), "state object %p #%llu %s%s", object,
                static_cast<unsigned long long>(info.serial),
                info.type == D3D12_STATE_OBJECT_TYPE_COLLECTION ? "collection" : "ray tracing pipeline",
                info.complete ? "" : " (incomplete record)");
  text += line;
  if (info.parent != nullptr) {
    std::snprintf(line, sizeof(line), " grown from %p", info.parent);
    text += line;
  }
  text += "\n";
  for (size_t i = 0; i < info.subs.size(); ++i) {
    const Sub& s = info.subs[i];
    std::snprintf(line, sizeof(line), "  [%zu] %s", i, TypeName(s.type));
    text += line;
    switch (s.type) {
      case D3D12_STATE_SUBOBJECT_TYPE_STATE_OBJECT_CONFIG:
        std::snprintf(line, sizeof(line), " flags 0x%x", static_cast<unsigned>(s.flags));
        text += line;
        break;
      case D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE:
      case D3D12_STATE_SUBOBJECT_TYPE_LOCAL_ROOT_SIGNATURE:
        std::snprintf(line, sizeof(line), " %p", static_cast<void*>(s.root_signature));
        text += line;
        break;
      case D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY:
      case D3D12_STATE_SUBOBJECT_TYPE_EXISTING_COLLECTION:
        if (s.collection != nullptr) {
          std::snprintf(line, sizeof(line), " %p", static_cast<void*>(s.collection));
          text += line;
        }
        if (!s.code.empty()) {
          std::snprintf(line, sizeof(line), " (%zu bytes)", s.code.size());
          text += line;
        }
        text += s.names.empty() ? " exports all" : " exports";
        for (size_t k = 0; k < s.names.size(); ++k)
          text += " " + Narrow(s.names[k]) + (s.renames[k].empty() ? "" : "<-" + Narrow(s.renames[k]));
        break;
      case D3D12_STATE_SUBOBJECT_TYPE_SUBOBJECT_TO_EXPORTS_ASSOCIATION:
        std::snprintf(line, sizeof(line), " of [%d] to", s.target);
        text += line;
        for (const std::wstring& name : s.names) text += " " + Narrow(name);
        break;
      case D3D12_STATE_SUBOBJECT_TYPE_DXIL_SUBOBJECT_TO_EXPORTS_ASSOCIATION:
        text += " of " + Narrow(s.target_name) + " to";
        for (const std::wstring& name : s.names) text += " " + Narrow(name);
        break;
      case D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG:
        std::snprintf(line, sizeof(line), " payload %u attributes %u", s.shader_config.MaxPayloadSizeInBytes,
                      s.shader_config.MaxAttributeSizeInBytes);
        text += line;
        break;
      case D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG:
        std::snprintf(line, sizeof(line), " recursion %u", s.pipeline_config.MaxTraceRecursionDepth);
        text += line;
        break;
      case D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP:
        text += " " + Narrow(s.hit_name) + ": closest " + Narrow(s.closest_hit) + ", any " + Narrow(s.any_hit) +
                ", intersection " + Narrow(s.intersection);
        break;
      default:
        break;
    }
    text += "\n";
  }
  return text;
}

HRESULT STDMETHODCALLTYPE HookCreateStateObject(ID3D12Device5* self, const D3D12_STATE_OBJECT_DESC* desc, REFIID riid,
                                                void** out) {
  const HRESULT hr = g_original(self, desc, riid, out);
  if (g_ours || FAILED(hr) || desc == nullptr || out == nullptr || *out == nullptr) return hr;
  Info info = Record(*desc);
  std::string text;
  std::function<void(const std::string&)> write;
  {
    std::lock_guard lock(g_mutex);
    info.serial = ++g_serial;
    write = g_write;
    if (write) text = Describe(*out, info);
    g_infos[*out] = std::move(info);
  }
  if (write && !text.empty()) write(text);
  return hr;
}

// The game grows its pipelines with additions (state object flag 0x4): recorded as their own sub-objects plus the
// state object they were grown from.
HRESULT STDMETHODCALLTYPE HookAddToStateObject(ID3D12Device7* self, const D3D12_STATE_OBJECT_DESC* addition,
                                               ID3D12StateObject* parent, REFIID riid, void** out) {
  const HRESULT hr = g_original_add(self, addition, parent, riid, out);
  if (g_ours || FAILED(hr) || addition == nullptr || out == nullptr || *out == nullptr) return hr;
  Info info = Record(*addition);
  info.parent = parent;
  std::string text;
  std::function<void(const std::string&)> write;
  {
    std::lock_guard lock(g_mutex);
    info.serial = ++g_serial;
    write = g_write;
    if (write) text = Describe(*out, info);
    g_infos[*out] = std::move(info);
  }
  if (write && !text.empty()) write(text);
  return hr;
}

HRESULT STDMETHODCALLTYPE HookCreateDescriptorHeap(ID3D12Device* self, const D3D12_DESCRIPTOR_HEAP_DESC* desc,
                                                   REFIID riid, void** out) {
  if (g_ours || desc == nullptr || out == nullptr || desc->Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV ||
      (desc->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) == 0 || desc->NumDescriptors < kMinGameHeap)
    return g_original_heap(self, desc, riid, out);
  D3D12_DESCRIPTOR_HEAP_DESC grown = *desc;
  grown.NumDescriptors += kReserved;
  HRESULT hr = g_original_heap(self, &grown, riid, out);
  const bool reserved = SUCCEEDED(hr) && *out != nullptr;
  if (!reserved) hr = g_original_heap(self, desc, riid, out);  // e.g. past the device's limit: as the game asked
  std::string text;
  std::function<void(const std::string&)> write;
  {
    std::lock_guard lock(g_mutex);
    if (reserved) g_heaps.push_back({*out, desc->NumDescriptors, kReserved});
    write = g_write;
  }
  char line[160];
  std::snprintf(line, sizeof(line), "descriptor heap %p: %u descriptors for the game%s\n",
                out != nullptr ? *out : nullptr, desc->NumDescriptors,
                reserved ? ", 1024 more at its end for the add-on" : "; could not grow it");
  if (write) write(line);
  return hr;
}

void STDMETHODCALLTYPE HookSetDescriptorHeaps(ID3D12GraphicsCommandList* self, UINT count,
                                              ID3D12DescriptorHeap* const* heaps) {
  {
    std::lock_guard lock(g_bound_mutex);
    g_bound[self] = {count > 0 && heaps != nullptr ? heaps[0] : nullptr,
                     count > 1 && heaps != nullptr ? heaps[1] : nullptr};
  }
  g_original_set_heaps(self, count, heaps);
}

bool Patch(void** slot, void* hook, void** original) {
  DWORD old = 0;
  if (!VirtualProtect(slot, sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) return false;
  *original = *slot;
  *slot = hook;
  VirtualProtect(slot, sizeof(void*), old, &old);
  FlushInstructionCache(GetCurrentProcess(), slot, sizeof(void*));
  return true;
}

void Unpatch(void** slot, void* hook, void* original) {
  DWORD old = 0;
  if (slot == nullptr || !VirtualProtect(slot, sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) return;
  if (*slot == hook) *slot = original;
  VirtualProtect(slot, sizeof(void*), old, &old);
}

// A pipeline's full recipe: the state object it was first created as, with every addition it was grown with (their
// collections, libraries, hit groups, local root signatures and associations; their repeated configs left out). Under
// g_mutex. False when a link of the chain was not recorded.
bool Merged(void* pipeline, Info* out, std::string* why) {
  std::vector<const Info*> chain;
  for (void* p = pipeline; p != nullptr;) {
    const auto it = g_infos.find(p);
    if (it == g_infos.end()) {
      char text[96];
      std::snprintf(text, sizeof(text), "state object %p was not recorded", p);
      *why = text;
      return false;
    }
    chain.push_back(&it->second);
    p = it->second.parent;
  }
  *out = *chain.back();  // the one created with CreateStateObject
  out->parent = nullptr;
  for (size_t c = chain.size() - 1; c-- > 0;) {
    const Info& addition = *chain[c];
    if (!addition.complete) out->complete = false;
    std::vector<int> index(addition.subs.size(), -1);  // where each kept sub-object of the addition went
    for (size_t i = 0; i < addition.subs.size(); ++i) {
      const D3D12_STATE_SUBOBJECT_TYPE t = addition.subs[i].type;
      if (t == D3D12_STATE_SUBOBJECT_TYPE_EXISTING_COLLECTION || t == D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY ||
          t == D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP || t == D3D12_STATE_SUBOBJECT_TYPE_LOCAL_ROOT_SIGNATURE ||
          t == D3D12_STATE_SUBOBJECT_TYPE_DXIL_SUBOBJECT_TO_EXPORTS_ASSOCIATION) {
        index[i] = static_cast<int>(out->subs.size());
        out->subs.push_back(addition.subs[i]);
      }
    }
    for (size_t i = 0; i < addition.subs.size(); ++i) {
      const Sub& s = addition.subs[i];
      if (s.type != D3D12_STATE_SUBOBJECT_TYPE_SUBOBJECT_TO_EXPORTS_ASSOCIATION || s.target < 0 ||
          index[s.target] < 0)
        continue;  // associations of the left-out configs go with them
      Sub copy = s;
      copy.target = index[s.target];
      out->subs.push_back(copy);
    }
  }
  return true;
}

// The exports of a recorded state object that can have shader identifiers: hit groups, and every library export (ray
// generation, miss and callable shaders; closest-hit and any-hit functions get none and are skipped later), including
// those of its collections.
void CollectNames(const Info& info, std::vector<std::wstring>* names, int depth = 0) {
  for (const Sub& s : info.subs) {
    if (s.type == D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP) {
      names->push_back(s.hit_name);
    } else if (s.type == D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY) {
      for (const std::wstring& name : s.names) names->push_back(name);
    } else if (s.type == D3D12_STATE_SUBOBJECT_TYPE_EXISTING_COLLECTION && depth == 0) {
      if (!s.names.empty()) {
        for (const std::wstring& name : s.names) names->push_back(name);
      } else if (const auto it = g_infos.find(s.collection); it != g_infos.end()) {
        CollectNames(it->second, names, depth + 1);
      }
    }
  }
}

// Builds a state object from a recorded one, with `library` (if any) added as one more DXIL library.
HRESULT Rebuild(ID3D12Device5* device, const Info& info, const void* library, size_t library_size,
                ID3D12StateObject** out) {
  struct Storage {
    D3D12_STATE_OBJECT_CONFIG config;
    D3D12_GLOBAL_ROOT_SIGNATURE global;
    D3D12_LOCAL_ROOT_SIGNATURE local;
    D3D12_NODE_MASK node;
    D3D12_DXIL_LIBRARY_DESC library;
    D3D12_EXISTING_COLLECTION_DESC collection;
    D3D12_SUBOBJECT_TO_EXPORTS_ASSOCIATION association;
    D3D12_DXIL_SUBOBJECT_TO_EXPORTS_ASSOCIATION dxil_association;
    D3D12_RAYTRACING_SHADER_CONFIG shader_config;
    D3D12_RAYTRACING_PIPELINE_CONFIG pipeline_config;
    D3D12_RAYTRACING_PIPELINE_CONFIG1 pipeline_config1;
    D3D12_HIT_GROUP_DESC hit_group;
    std::vector<D3D12_EXPORT_DESC> exports;
    std::vector<LPCWSTR> names;
  };
  const size_t n = info.subs.size() + (library != nullptr ? 1 : 0);
  std::vector<Storage> storage(n);
  std::vector<D3D12_STATE_SUBOBJECT> subs(n);
  const auto exports = [](const Sub& s, Storage* st) {
    for (size_t k = 0; k < s.names.size(); ++k)
      st->exports.push_back({s.names[k].c_str(), s.renames[k].empty() ? nullptr : s.renames[k].c_str(),
                             s.export_flags[k]});
  };
  for (size_t i = 0; i < info.subs.size(); ++i) {
    const Sub& s = info.subs[i];
    Storage& st = storage[i];
    subs[i].Type = s.type;
    switch (s.type) {
      case D3D12_STATE_SUBOBJECT_TYPE_STATE_OBJECT_CONFIG:
        st.config.Flags = s.flags;
        subs[i].pDesc = &st.config;
        break;
      case D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE:
        st.global.pGlobalRootSignature = s.root_signature;
        subs[i].pDesc = &st.global;
        break;
      case D3D12_STATE_SUBOBJECT_TYPE_LOCAL_ROOT_SIGNATURE:
        st.local.pLocalRootSignature = s.root_signature;
        subs[i].pDesc = &st.local;
        break;
      case D3D12_STATE_SUBOBJECT_TYPE_NODE_MASK:
        st.node.NodeMask = s.node_mask;
        subs[i].pDesc = &st.node;
        break;
      case D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY:
        if (s.code.empty()) return E_INVALIDARG;
        exports(s, &st);
        st.library.DXILLibrary = {s.code.data(), s.code.size()};
        st.library.NumExports = static_cast<UINT>(st.exports.size());
        st.library.pExports = st.exports.empty() ? nullptr : st.exports.data();
        subs[i].pDesc = &st.library;
        break;
      case D3D12_STATE_SUBOBJECT_TYPE_EXISTING_COLLECTION:
        exports(s, &st);
        st.collection.pExistingCollection = s.collection;
        st.collection.NumExports = static_cast<UINT>(st.exports.size());
        st.collection.pExports = st.exports.empty() ? nullptr : st.exports.data();
        subs[i].pDesc = &st.collection;
        break;
      case D3D12_STATE_SUBOBJECT_TYPE_SUBOBJECT_TO_EXPORTS_ASSOCIATION:
        if (s.target < 0 || static_cast<size_t>(s.target) >= info.subs.size()) return E_INVALIDARG;
        for (const std::wstring& name : s.names) st.names.push_back(name.c_str());
        st.association.pSubobjectToAssociate = &subs[s.target];
        st.association.NumExports = static_cast<UINT>(st.names.size());
        st.association.pExports = st.names.empty() ? nullptr : st.names.data();
        subs[i].pDesc = &st.association;
        break;
      case D3D12_STATE_SUBOBJECT_TYPE_DXIL_SUBOBJECT_TO_EXPORTS_ASSOCIATION:
        for (const std::wstring& name : s.names) st.names.push_back(name.c_str());
        st.dxil_association.SubobjectToAssociate = s.target_name.c_str();
        st.dxil_association.NumExports = static_cast<UINT>(st.names.size());
        st.dxil_association.pExports = st.names.empty() ? nullptr : st.names.data();
        subs[i].pDesc = &st.dxil_association;
        break;
      case D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG:
        st.shader_config = s.shader_config;
        subs[i].pDesc = &st.shader_config;
        break;
      case D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG:
        st.pipeline_config = s.pipeline_config;
        subs[i].pDesc = &st.pipeline_config;
        break;
      case D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG1:
        st.pipeline_config1 = s.pipeline_config1;
        subs[i].pDesc = &st.pipeline_config1;
        break;
      case D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP:
        st.hit_group.HitGroupExport = s.hit_name.c_str();
        st.hit_group.Type = s.hit_type;
        st.hit_group.AnyHitShaderImport = s.any_hit.empty() ? nullptr : s.any_hit.c_str();
        st.hit_group.ClosestHitShaderImport = s.closest_hit.empty() ? nullptr : s.closest_hit.c_str();
        st.hit_group.IntersectionShaderImport = s.intersection.empty() ? nullptr : s.intersection.c_str();
        subs[i].pDesc = &st.hit_group;
        break;
      default:
        return E_INVALIDARG;
    }
  }
  if (library != nullptr) {
    Storage& st = storage[n - 1];
    st.library.DXILLibrary = {library, library_size};
    st.library.NumExports = 0;
    st.library.pExports = nullptr;
    subs[n - 1] = {D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &st.library};
  }
  const D3D12_STATE_OBJECT_DESC desc = {info.type, static_cast<UINT>(n), subs.data()};
  g_ours = true;
  const HRESULT hr = device->lpVtbl->CreateStateObject(device, &desc, IID_ID3D12StateObject,
                                                       reinterpret_cast<void**>(out));
  g_ours = false;
  return hr;
}

std::string Hex(const void* data, size_t size) {
  std::string out;
  char b[4];
  for (size_t i = 0; i < size; ++i) {
    std::snprintf(b, sizeof(b), "%02x", static_cast<const uint8_t*>(data)[i]);
    out += b;
  }
  return out;
}

}  // namespace

bool Install(void* native_device, std::function<void(const std::string&)> write) {
  if (g_slot != nullptr || native_device == nullptr) return g_slot != nullptr;
  auto* const device = static_cast<ID3D12Device*>(native_device);
  ID3D12Device5* device5 = nullptr;
  if (FAILED(device->lpVtbl->QueryInterface(device, IID_ID3D12Device5, reinterpret_cast<void**>(&device5))))
    return false;
  void** const vtable = *reinterpret_cast<void***>(device5);
  void** const slot = vtable + offsetof(ID3D12Device5Vtbl, CreateStateObject) / sizeof(void*);
  device5->lpVtbl->Release(device5);
  std::lock_guard lock(g_mutex);
  g_write = std::move(write);
  g_hook = reinterpret_cast<void*>(&HookCreateStateObject);
  void* original = nullptr;
  if (!Patch(slot, g_hook, &original)) return false;
  g_original = reinterpret_cast<CreateStateObjectFn>(original);
  g_slot = slot;
  // CreateDescriptorHeap (ID3D12Device): the game's shader-visible view heaps grown by a block for the add-on.
  {
    void** const vtable0 = *reinterpret_cast<void***>(device);
    void** const slot_heap = vtable0 + offsetof(ID3D12DeviceVtbl, CreateDescriptorHeap) / sizeof(void*);
    g_hook_heap = reinterpret_cast<void*>(&HookCreateDescriptorHeap);
    void* original_heap = nullptr;
    if (Patch(slot_heap, g_hook_heap, &original_heap)) {
      g_original_heap = reinterpret_cast<CreateDescriptorHeapFn>(original_heap);
      g_slot_heap = slot_heap;
    }
  }
  // AddToStateObject (ID3D12Device7), with which the game grows its pipelines.
  ID3D12Device7* device7 = nullptr;
  if (SUCCEEDED(device->lpVtbl->QueryInterface(device, IID_ID3D12Device7, reinterpret_cast<void**>(&device7)))) {
    void** const vtable7 = *reinterpret_cast<void***>(device7);
    void** const slot_add = vtable7 + offsetof(ID3D12Device7Vtbl, AddToStateObject) / sizeof(void*);
    device7->lpVtbl->Release(device7);
    g_hook_add = reinterpret_cast<void*>(&HookAddToStateObject);
    void* original_add = nullptr;
    if (Patch(slot_add, g_hook_add, &original_add)) {
      g_original_add = reinterpret_cast<AddToStateObjectFn>(original_add);
      g_slot_add = slot_add;
    }
  }
  // SetDescriptorHeaps, found in the vtable of a command list of our own (the runtime's, which the game's share).
  ID3D12CommandAllocator* allocator = nullptr;
  ID3D12GraphicsCommandList* list = nullptr;
  if (SUCCEEDED(device->lpVtbl->CreateCommandAllocator(device, D3D12_COMMAND_LIST_TYPE_DIRECT, IID_ID3D12CommandAllocator,
                                                       reinterpret_cast<void**>(&allocator))) &&
      SUCCEEDED(device->lpVtbl->CreateCommandList(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, nullptr,
                                                  IID_ID3D12GraphicsCommandList, reinterpret_cast<void**>(&list)))) {
    void** const vtable_list = *reinterpret_cast<void***>(list);
    void** const slot_set = vtable_list + offsetof(ID3D12GraphicsCommandListVtbl, SetDescriptorHeaps) / sizeof(void*);
    g_hook_set_heaps = reinterpret_cast<void*>(&HookSetDescriptorHeaps);
    void* original_set = nullptr;
    if (Patch(slot_set, g_hook_set_heaps, &original_set)) {
      g_original_set_heaps = reinterpret_cast<SetDescriptorHeapsFn>(original_set);
      g_slot_set_heaps = slot_set;
    }
  }
  if (list != nullptr) {
    list->lpVtbl->Close(list);
    list->lpVtbl->Release(list);
  }
  if (allocator != nullptr) allocator->lpVtbl->Release(allocator);
  if (g_write)
    g_write(g_slot_set_heaps != nullptr ? "following SetDescriptorHeaps\n" : "could not hook SetDescriptorHeaps\n");
  return true;
}

void Uninstall() {
  Unpatch(g_slot, g_hook, reinterpret_cast<void*>(g_original));
  Unpatch(g_slot_add, g_hook_add, reinterpret_cast<void*>(g_original_add));
  Unpatch(g_slot_heap, g_hook_heap, reinterpret_cast<void*>(g_original_heap));
  Unpatch(g_slot_set_heaps, g_hook_set_heaps, reinterpret_cast<void*>(g_original_set_heaps));
  std::lock_guard lock(g_mutex);
  g_slot = nullptr;
  g_slot_add = nullptr;
  g_slot_heap = nullptr;
  g_slot_set_heaps = nullptr;
  g_write = nullptr;
}

bool BoundHeaps(void* native_command_list, void* heaps[2]) {
  heaps[0] = heaps[1] = nullptr;
  std::lock_guard lock(g_bound_mutex);
  const auto it = g_bound.find(native_command_list);
  if (it == g_bound.end()) return false;
  heaps[0] = it->second.first;
  heaps[1] = it->second.second;
  return true;
}

std::vector<GrownHeap> GrownHeaps() {
  std::lock_guard lock(g_mutex);
  return g_heaps;
}

void* BuildPipeline(void* native_device, void* game_pipeline, const void* library, size_t library_size,
                    void** global_root_signature, std::string* why) {
  Info info;
  {
    std::lock_guard lock(g_mutex);
    if (!Merged(game_pipeline, &info, why)) return nullptr;
  }
  if (info.type != D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE) {
    *why = "not a ray tracing pipeline";
    return nullptr;
  }
  if (!info.complete) {
    *why = "its record is incomplete";
    return nullptr;
  }
  *global_root_signature = nullptr;
  for (const Sub& s : info.subs)
    if (s.type == D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE) *global_root_signature = s.root_signature;
  auto* const device = static_cast<ID3D12Device*>(native_device);
  ID3D12Device5* device5 = nullptr;
  if (FAILED(device->lpVtbl->QueryInterface(device, IID_ID3D12Device5, reinterpret_cast<void**>(&device5)))) {
    *why = "no ID3D12Device5";
    return nullptr;
  }
  ID3D12StateObject* ours = nullptr;
  const HRESULT hr = Rebuild(device5, info, library, library_size, &ours);
  device5->lpVtbl->Release(device5);
  if (FAILED(hr) || ours == nullptr) {
    char text[64];
    std::snprintf(text, sizeof(text), "creation failed 0x%08lx", static_cast<unsigned long>(hr));
    *why = text;
    return nullptr;
  }
  size_t collections = 0;
  for (const Sub& s : info.subs) collections += s.type == D3D12_STATE_SUBOBJECT_TYPE_EXISTING_COLLECTION;
  char text[96];
  std::snprintf(text, sizeof(text), "%zu collections, %zu sub-objects", collections, info.subs.size() + 1);
  *why = text;
  return ours;
}

bool ShaderIdentifier(void* state_object, const wchar_t* name, void* out) {
  auto* const object = static_cast<ID3D12StateObject*>(state_object);
  ID3D12StateObjectProperties* props = nullptr;
  if (FAILED(object->lpVtbl->QueryInterface(object, IID_ID3D12StateObjectProperties,
                                            reinterpret_cast<void**>(&props))))
    return false;
  const void* const id = props->lpVtbl->GetShaderIdentifier(props, name);
  if (id != nullptr) std::memcpy(out, id, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES);
  props->lpVtbl->Release(props);
  return id != nullptr;
}

void Release(void* state_object) {
  if (state_object != nullptr)
    static_cast<ID3D12StateObject*>(state_object)->lpVtbl->Release(static_cast<ID3D12StateObject*>(state_object));
}

bool Known(void* state_object, std::string* summary) {
  std::lock_guard lock(g_mutex);
  const auto it = g_infos.find(state_object);
  if (it == g_infos.end()) return false;
  if (summary != nullptr) {
    size_t collections = 0, libraries = 0, hit_groups = 0;
    for (const Sub& s : it->second.subs) {
      collections += s.type == D3D12_STATE_SUBOBJECT_TYPE_EXISTING_COLLECTION;
      libraries += s.type == D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY;
      hit_groups += s.type == D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP;
    }
    char text[160];
    std::snprintf(text, sizeof(text), "#%llu %s, %zu collections, %zu libraries, %zu hit groups%s",
                  static_cast<unsigned long long>(it->second.serial),
                  it->second.type == D3D12_STATE_OBJECT_TYPE_COLLECTION ? "collection" : "ray tracing pipeline",
                  collections, libraries, hit_groups, it->second.complete ? "" : " (incomplete record)");
    *summary = text;
  }
  return true;
}

std::string CompareIdentifiers(void* native_device, void* game_pipeline, const void* library, size_t library_size,
                               const wchar_t* raygen) {
  Info info;
  std::vector<std::wstring> names;
  {
    std::lock_guard lock(g_mutex);
    std::string why;
    if (!Merged(game_pipeline, &info, &why)) return why;
    CollectNames(info, &names);
  }
  if (info.type != D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE) return "not a ray tracing pipeline";
  if (!info.complete) return "its record is incomplete";

  auto* const device = static_cast<ID3D12Device*>(native_device);
  ID3D12Device5* device5 = nullptr;
  if (FAILED(device->lpVtbl->QueryInterface(device, IID_ID3D12Device5, reinterpret_cast<void**>(&device5))))
    return "no ID3D12Device5";
  auto* const game = static_cast<ID3D12StateObject*>(game_pipeline);
  ID3D12StateObjectProperties* game_props = nullptr;
  if (FAILED(game->lpVtbl->QueryInterface(game, IID_ID3D12StateObjectProperties,
                                          reinterpret_cast<void**>(&game_props)))) {
    device5->lpVtbl->Release(device5);
    return "no ID3D12StateObjectProperties";
  }
  std::vector<std::pair<std::wstring, std::vector<uint8_t>>> ids;
  for (const std::wstring& name : names) {
    const void* const id = game_props->lpVtbl->GetShaderIdentifier(game_props, name.c_str());
    if (id == nullptr) continue;
    const auto* const bytes = static_cast<const uint8_t*>(id);
    ids.emplace_back(name, std::vector<uint8_t>(bytes, bytes + D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES));
  }
  game_props->lpVtbl->Release(game_props);

  std::string report;
  char text[512];
  std::snprintf(text, sizeof(text), "%zu exports, %zu with identifiers in the game's pipeline", names.size(),
                ids.size());
  report = text;
  for (int pass = 0; pass < 2; ++pass) {
    ID3D12StateObject* ours = nullptr;
    const HRESULT hr = Rebuild(device5, info, pass == 1 ? library : nullptr, pass == 1 ? library_size : 0, &ours);
    if (FAILED(hr) || ours == nullptr) {
      std::snprintf(text, sizeof(text), "; %s: creation failed 0x%08lx", pass == 0 ? "exact copy" : "with ours",
                    static_cast<unsigned long>(hr));
      report += text;
      continue;
    }
    ID3D12StateObjectProperties* props = nullptr;
    size_t same = 0, missing = 0;
    std::string example;
    bool raygen_ok = false;
    if (SUCCEEDED(ours->lpVtbl->QueryInterface(ours, IID_ID3D12StateObjectProperties,
                                               reinterpret_cast<void**>(&props)))) {
      for (const auto& [name, id] : ids) {
        const void* const mine = props->lpVtbl->GetShaderIdentifier(props, name.c_str());
        if (mine == nullptr) {
          ++missing;
        } else if (std::memcmp(mine, id.data(), id.size()) == 0) {
          ++same;
        } else if (example.empty()) {
          example = " (e.g. " + Narrow(name) + ": game " + Hex(id.data(), 8) + ", ours " + Hex(mine, 8) + ")";
        }
      }
      raygen_ok = pass == 1 && raygen != nullptr && props->lpVtbl->GetShaderIdentifier(props, raygen) != nullptr;
      props->lpVtbl->Release(props);
    }
    ours->lpVtbl->Release(ours);
    std::snprintf(text, sizeof(text), "; %s: %zu of %zu identical, %zu missing%s", pass == 0 ? "exact copy" : "with ours",
                  same, ids.size(), missing, pass == 1 ? (raygen_ok ? ", our ray generation shader found" : ", our ray generation shader MISSING") : "");
    report += text + example;
  }
  device5->lpVtbl->Release(device5);
  return report;
}

}  // namespace p3rdlss::rtcapture
