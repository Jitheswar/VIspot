/* Builder root layout and all-or-nothing admission (MIT OR Apache-2.0). */
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <d3d12.h>
#include <stdio.h>
#include "../../shims/d3d12_xs/bvh_builder.h"

#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (0)
typedef HRESULT (WINAPI *serialize_fn)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *, ID3DBlob **, ID3DBlob **);

static int check_dxil_group(void) {
    uint32_t dxil[] = {
        0x43425844, 0, 0, 0, 0, 1, 112, 2, 40, 52,
        0x4c495844, 4, 1,
        0x30565350, 52,
        48, 0, 0, 0, 0, 0, 0, 5, 0, 0, 8, 4, 1,
    };
    uint32_t group[3];
    CHECK(sizeof dxil == dxil[6]);
    CHECK(builder_dxil_group(dxil, sizeof dxil, group));
    CHECK(group[0] == 8 && group[1] == 4 && group[2] == 1);
    CHECK(!builder_dxil_group(dxil, sizeof dxil - 1, group));
    dxil[22] = 0; /* Pixel stage. */
    CHECK(!builder_dxil_group(dxil, sizeof dxil, group));
    dxil[22] = 5;
    dxil[25] = 0; /* No X dimension. */
    CHECK(!builder_dxil_group(dxil, sizeof dxil, group));
    dxil[25] = 1024;
    CHECK(!builder_dxil_group(dxil, sizeof dxil, group)); /* product > 1024 */
    dxil[25] = 8;
    dxil[9] = 0; /* Chunk offset points into the header. */
    CHECK(!builder_dxil_group(dxil, sizeof dxil, group));
    return 0;
}

static int check_batch(void) {
    bvh_builder_batch batch = {0};
    bvh_builder_shader s = {.bytes = 100};
    for (unsigned i = 0; i < BVH_BUILDER_UNIQUE; ++i) {
        s.hash = i;
        bvh_builder_add(&batch, &s);
        CHECK(!bvh_builder_ready(&batch));
    }
    bvh_builder_batch failed = batch;
    bvh_builder_add(&failed, NULL);
    bvh_builder_add(&failed, &s);
    CHECK(failed.failed && !bvh_builder_ready(&failed));

    bvh_builder_batch extra = batch;
    s.hash = BVH_BUILDER_UNIQUE;
    bvh_builder_add(&extra, &s);
    CHECK(extra.failed && !bvh_builder_ready(&extra));

    s.hash = 0;
    bvh_builder_add(&batch, &s);
    CHECK(bvh_builder_ready(&batch));
    bvh_builder_add(&batch, &s);
    CHECK(batch.failed && !bvh_builder_ready(&batch));
    return 0;
}

static int check_root(serialize_fn serialize, D3D_ROOT_SIGNATURE_VERSION version, BOOL builder) {
    CHECK(SetEnvironmentVariableA("VISPOT_BVH_BUILDER", builder ? "1" : "0"));
    D3D12_ROOT_PARAMETER p0 = {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV, .Descriptor = {3, 5}};
    D3D12_ROOT_PARAMETER1 p1 = {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV,
        .Descriptor = {3, 5, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE}};
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC root = {.Version = version};
    if (version == D3D_ROOT_SIGNATURE_VERSION_1_0)
        root.Desc_1_0 = (D3D12_ROOT_SIGNATURE_DESC){1, &p0, 0, NULL, 0x03000000u};
    else root.Desc_1_1 = (D3D12_ROOT_SIGNATURE_DESC1){1, &p1, 0, NULL, 0x03000000u};
    ID3DBlob *blob = NULL;
    CHECK(SUCCEEDED(serialize(&root, &blob, NULL)));
    ID3D12VersionedRootSignatureDeserializer *d = NULL;
    CHECK(SUCCEEDED(D3D12CreateVersionedRootSignatureDeserializer(ID3D10Blob_GetBufferPointer(blob),
                     ID3D10Blob_GetBufferSize(blob), &IID_ID3D12VersionedRootSignatureDeserializer, (void **)&d)));
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *out =
        ID3D12VersionedRootSignatureDeserializer_GetUnconvertedRootSignatureDesc(d);
    CHECK(out && out->Version == version);
    unsigned n = builder ? 3 : 1;
    if (version == D3D_ROOT_SIGNATURE_VERSION_1_0) {
        CHECK(out->Desc_1_0.Flags == 0 && out->Desc_1_0.NumParameters == n);
        const D3D12_ROOT_PARAMETER *p = out->Desc_1_0.pParameters;
        CHECK(p[0].ParameterType == D3D12_ROOT_PARAMETER_TYPE_CBV && p[0].Descriptor.ShaderRegister == 3 &&
              p[0].Descriptor.RegisterSpace == 5);
        if (builder) CHECK(p[1].ParameterType == D3D12_ROOT_PARAMETER_TYPE_SRV &&
                           p[1].Descriptor.RegisterSpace == BVH_BUILDER_SPACE &&
                           p[1].Descriptor.ShaderRegister == BVH_BUILDER_REGISTER);
        if (builder) CHECK(p[2].ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS &&
                           p[2].ShaderVisibility == D3D12_SHADER_VISIBILITY_ALL &&
                           p[2].Constants.RegisterSpace == BVH_THREAD_LIMIT_SPACE &&
                           p[2].Constants.ShaderRegister == BVH_THREAD_LIMIT_REGISTER &&
                           p[2].Constants.Num32BitValues == BVH_THREAD_LIMIT_WORDS);
    } else {
        CHECK(out->Desc_1_1.Flags == 0 && out->Desc_1_1.NumParameters == n);
        const D3D12_ROOT_PARAMETER1 *p = out->Desc_1_1.pParameters;
        CHECK(p[0].ParameterType == D3D12_ROOT_PARAMETER_TYPE_CBV && p[0].Descriptor.ShaderRegister == 3 &&
              p[0].Descriptor.RegisterSpace == 5 && p[0].Descriptor.Flags == p1.Descriptor.Flags);
        if (builder) CHECK(p[1].ParameterType == D3D12_ROOT_PARAMETER_TYPE_SRV &&
                           p[1].Descriptor.RegisterSpace == BVH_BUILDER_SPACE &&
                           p[1].Descriptor.ShaderRegister == BVH_BUILDER_REGISTER &&
                           p[1].Descriptor.Flags == D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE);
        if (builder) CHECK(p[2].ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS &&
                           p[2].ShaderVisibility == D3D12_SHADER_VISIBILITY_ALL &&
                           p[2].Constants.RegisterSpace == BVH_THREAD_LIMIT_SPACE &&
                           p[2].Constants.ShaderRegister == BVH_THREAD_LIMIT_REGISTER &&
                           p[2].Constants.Num32BitValues == BVH_THREAD_LIMIT_WORDS);
    }
    ID3D12VersionedRootSignatureDeserializer_Release(d);
    ID3D10Blob_Release(blob);
    return 0;
}

int main(void) {
    HMODULE shim = LoadLibraryA("d3d12_xs.dll");
    serialize_fn serialize = shim ? (void *)GetProcAddress(shim, "D3D12SerializeVersionedRootSignature") : NULL;
    CHECK(serialize);
    CHECK(!check_batch());
    CHECK(!check_dxil_group());
    CHECK(bvh_group_count(0, 32) == 0);
    CHECK(bvh_group_count(32, 32) == 1);
    CHECK(bvh_group_count(33, 32) == 2);
    CHECK(bvh_group_count(UINT32_MAX, 32) == UINT32_MAX / 32 + 1);
    CHECK(!check_root(serialize, D3D_ROOT_SIGNATURE_VERSION_1_0, FALSE));
    CHECK(!check_root(serialize, D3D_ROOT_SIGNATURE_VERSION_1_0, TRUE));
    CHECK(!check_root(serialize, D3D_ROOT_SIGNATURE_VERSION_1_1, TRUE));
    puts("PASS d3d12 BVH builder root layout and batch admission");
    return 0;
}
