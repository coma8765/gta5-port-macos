// Included in compiled_artifact.mm within namespace ps5::gpu.
namespace {
id<MTLTexture> indexed_grid_sampled(id<MTLDevice> device, const std::array<Word,8>& d,
                                    std::span<const Snapshot> memory, Word binding) {
    // Match the shader's dimension and scalar type before sharing a sampled
    // draw view. The descriptor decoders validate the format and full planes.
    if (binding == 3 && (d[1]&0x1ff00000u) == (13u<<20) && indexed_r16_mip_control(d[3])) {
        // BASE_LEVEL == LAST_LEVEL. Gather at Metal LOD zero sees only
        // this guest level, with the stored half bits interpreted as float.
        const auto mip = indexed_r16_mip(d);
        IndexedComputeImage view{{mip.address,mip.bytes},resource_range(mip.address,mip.bytes,memory),
                                 mip.width,mip.height,1,2,false};
        view.layout = IndexedComputeImage::Layout::tiled_r16_mip;
        view.level = mip.level;
        const auto linear = indexed_storage_linear(view);
        auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR16Float
                                    width:view.width height:view.height mipmapped:NO];
        desc.storageMode = MTLStorageModeShared;
        desc.usage = MTLTextureUsageShaderRead;
        auto texture = [device newTextureWithDescriptor:desc];
        if (!texture) fail("indexed_grid_texture_allocation");
        [texture replaceRegion:MTLRegionMake2D(0,0,view.width,view.height) mipmapLevel:0
                     withBytes:linear.data() bytesPerRow:size_t(view.width)*2];
        return texture;
    }
    const bool tiled_uint = d[3] == 0x91800204 && (d[1] & ~0xc00000ffu) == (5u << 20);
    if (grid_color_sample(binding,d) ||
        (binding == 3 && indexed_data_control(d[3]) && !tiled_uint) ||
        (binding == 10 && tiled_uint) ||
        (binding == 4 && d[3] == 0xd0900fac) ||
        (binding == 7 && (d[3] == 0xa0500f2e || d[3] == 0xa1b00fac || d[3] == 0xa0900204 || d[3] == 0xa1b00204))) {
        bool mipmapped = false;
        return indexed_sampled_uma(device,d,memory,mipmapped);
    }

    if (binding == 10 && (d[3] == 0x9000022c || d[3] == 0x90000204)) {
        const bool r8 = d[3] == 0x90000204;
        const auto view = r8 ? indexed_linear_r8_uint(d) : linear_data_image(d);
        const auto format = r8 ? MTLPixelFormatR8Uint : MTLPixelFormatRG16Uint;
        const auto bytes = resource_range(view.address,view.bytes,memory);
        auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                    width:view.width height:view.height mipmapped:NO];
        desc.storageMode = MTLStorageModeShared;
        desc.usage = MTLTextureUsageShaderRead;
        auto texture = [device newTextureWithDescriptor:desc];
        if (!texture) fail("indexed_grid_texture_allocation");
        [texture replaceRegion:MTLRegionMake2D(0,0,view.width,view.height) mipmapLevel:0
                     withBytes:bytes.data() bytesPerRow:view.bytes/view.height];
        return texture;
    }

    if (binding == 10) {
        // Format11_11_10UInt. The compiled image load extracts the three
        // fields from X, so supply the exact packed word, without conversion.
        const auto view = indexed_sampled_packed_view(d,memory);
        const auto linear = indexed_storage_linear(view);
        auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint
                                    width:view.width height:view.height mipmapped:NO];
        desc.storageMode = MTLStorageModeShared;
        desc.usage = MTLTextureUsageShaderRead;
        auto texture = [device newTextureWithDescriptor:desc];
        if (!texture) fail("indexed_grid_texture_allocation");
        [texture replaceRegion:MTLRegionMake2D(0,0,view.width,view.height) mipmapLevel:0
                     withBytes:linear.data() bytesPerRow:size_t(view.width)*4];
        return texture;
    }

    // AnyPS5 GuestTextureResource.cpp permits a cube through Image2DArray.
    // TextureTiling.cpp FillTiledMipLayout: a single level has no mip tail.
    // For these one-texel views, the only active texel in each slice starts
    // at its block origin (standard 256 B cube or thin R64KBX volume).
    const bool cube = binding == 4 && d[3] == 0xb0100f2e && d[4] == 5;
    const bool volume = binding == 7 && d[3] == 0xa1b00f2e && !d[4];
    if ((!cube && !volume) || (d[1] & ~255u) != (56u << 20) ||
        d[2] || d[5] != 0x700000 || d[6] || d[7])
        fail("unsupported_indexed_grid_sample");
    const Address base = (Address(d[0]) << 8) | (Address(d[1]&255) << 40);
    const size_t slices = cube ? 6 : 1, stride = cube ? 256 : 65536;
    if (!base || base % stride) fail("invalid_indexed_grid_sample_base");
    const auto data = resource_range(base,slices*stride,memory);
    auto desc = [MTLTextureDescriptor new];
    desc.textureType = cube ? MTLTextureType2DArray : MTLTextureType3D;
    desc.pixelFormat = MTLPixelFormatBGRA8Unorm;
    desc.width = desc.height = desc.depth = 1;
    desc.arrayLength = slices;
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageShaderRead;
    auto texture = [device newTextureWithDescriptor:desc];
    if (!texture) fail("indexed_grid_texture_allocation");
    for (size_t slice = 0; slice < slices; ++slice)
        [texture replaceRegion:MTLRegionMake3D(0,0,0,1,1,1) mipmapLevel:0 slice:slice
                     withBytes:data.data()+slice*stride bytesPerRow:4 bytesPerImage:4];
    return texture;
}

id<MTLSamplerState> indexed_grid_sampler(id<MTLDevice> device, const std::array<Word,4>& d) {
    id<MTLSamplerState> sampler;
    if (d == std::array<Word,4>{0x92,0xfff000,0x0a500000,0}) {
        // GuestSamplerResource.cpp: normalized, clamp XYZ, linear min/mag,
        // mip filter 2 (linear), U4.8 maximum LOD.
        auto desc = [MTLSamplerDescriptor new];
        desc.sAddressMode = desc.tAddressMode = desc.rAddressMode = MTLSamplerAddressModeClampToEdge;
        desc.minFilter = desc.magFilter = MTLSamplerMinMagFilterLinear;
        desc.mipFilter = MTLSamplerMipFilterLinear;
        desc.lodMaxClamp = 4095.f / 256.f;
        sampler = [device newSamplerStateWithDescriptor:desc];
    } else sampler = indexed_sampler(device,d,false);
    if (!sampler) fail("indexed_grid_sampler_allocation");
    return sampler;
}
}
