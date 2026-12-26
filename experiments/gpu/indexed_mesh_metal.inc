// Included in compiled_artifact.mm's indexed stage loader. All metadata
// and code come from the same hash-checked, operator-provided pack.
std::array<Word,3> indexed_mesh_abi(NSDictionary* abi, const IndexedDrawStep& draw,
                                    const IndexedStage& vs) {
    auto plan = indexed_mesh_plan(draw);
    auto push = object(abi[@"push_constant"]);
    const auto local = words(abi[@"local"]);
    const bool wave32 = *register_value(draw.registers,0xa2d5) & 0x400000;
    if (![@"mesh_main" isEqual:abi[@"entry_point"]] || word(abi[@"buffer_size_table_index"]) != 30 ||
        word(push[@"metal_index"]) || word(push[@"declared_bytes"]) != 128 ||
        !boolean(abi[@"writes_layer"]) || ![@"triangle" isEqual:abi[@"output_topology"]] ||
        word(abi[@"output_vertices"]) != plan.maxVertices ||
        word(abi[@"output_primitives"]) != plan.maxPrimitives ||
        local.size()!=3 || local[1]!=1 || local[2]!=1 ||
        local[0] != plan.threadsPerGroup/(wave32 ? 1 : 2))
        fail("invalid_mesh_stage_abi");
    // Metal slots 1..count mirror the CPU-validated guest buffer array.
    // After those come BDA pages, faults, flattened SRT and (when
    // spilling) ShaderData. Slot 30 remains the byte size table.
    const auto count = vs.mesh.buffers.size();
    const bool spill = !draw.indices.automatic;
    const Word last_binding = spill ? 62 : 61;
    const size_t resources = spill ? 5 : 4;
    if (count != (spill ? 13u : 4u) || vs.input.module.bindings.size()!=resources)
        fail("invalid_mesh_resource_count");
    std::set<Word> seen;
    for (id item in array(abi[@"resources"],resources)) {
        auto r = object(item);
        const Word slot = word(r[@"binding"]);
        if ((slot && (slot<59 || slot>last_binding)) || !seen.insert(slot).second ||
            word(r[@"set"]) || ![@"storage_buffer" isEqual:r[@"type"]] ||
            word(r[@"metal_index"]) != (slot ? count+1+(slot-59) : 1) ||
            word(r[@"count"]) != (slot ? 1 : count) ||
            boolean(r[@"needs_byte_size"]) != (slot==0 || slot==59))
            fail("invalid_mesh_resource_abi");
    }
    if (seen.size()!=resources) fail("missing_mesh_resource_abi");
    return {local[0],local[1],local[2]};
}

// AnyPS5 BdaAbi v1. The shader can translate only the read-only intervals
// observed from the current command's scalar loads. No host pointer is exposed.
struct MeshAddressTable {
    struct Range { uint64_t begin,end,gpu; Word permissions,reserved; };
    static_assert(sizeof(Range)==32);
    std::vector<id<MTLBuffer>> backing;
    id<MTLBuffer> fault = nil;

    void bind(id<MTLDevice> device, id<MTLRenderCommandEncoder> encoder,
              const IndexedStage& vs, const IndexedMeshDispatch& grid,
              const IndexedPacket& packet, std::span<const Snapshot> current) {
        // Draw.cpp MeshIndexBufferDescriptor and InstructionTranslator.cpp:
        // the mesh entry extracts each index from a dword, then adds the
        // pushed base vertex itself. Never upload CPU-rebased indices.
        const auto width = grid.push[3] & 0xffffu;
        if (width != packet.width || grid.push[0] != packet.count ||
            packet.automatic != (width == 0)) fail("invalid_mesh_index_push");
        if (!packet.automatic) {
            const auto descriptor = indexed_mesh_index_descriptor(packet);
            const auto raw = resource_range(packet.address,descriptor[2],current);
            if (!std::ranges::equal(raw,vs.mesh.buffers[0])) fail("mesh_index_mismatch");
        }
        const auto table_index = vs.mesh.buffers.size()+1;
        std::array<Word,15> sizes{};
        auto push = vs.bindings.push;
        std::memcpy(push.data()+grid.push_offset,grid.push.data(),sizeof(grid.push));
        [encoder setMeshBytes:push.data() length:push.size() atIndex:0];
        auto buffer = [&](const void* data, size_t length) {
            auto b = [device newBufferWithBytes:data length:length options:MTLResourceStorageModeShared];
            if (!b) fail("mesh_buffer_allocation");
            backing.push_back(b);
            return b;
        };
        const auto& bindings = vs.input.module.bindings;
        const auto descriptors = std::span(bindings.front().guest_descriptor);
        if (descriptors.size()!=4*vs.mesh.buffers.size()) fail("invalid_mesh_descriptor_count");
        for (size_t i=0;i<vs.mesh.buffers.size();++i) {
            const auto bytes = vs.mesh.buffers[i];
            // The CPU resolver proves inactivity. Only a disabled automatic
            // index or null selected V# can use a zero-length Metal slot.
            const bool inert = packet.automatic ? i==0 :
                (i==4 || i==5 || i==7 || i==9) &&
                std::ranges::all_of(descriptors.subspan(4*i,4),[](Word v){ return !v; });
            if (bytes.empty() != inert || bytes.size()>max_submission_bytes)
                fail("mesh_buffer_extent");
            const Word unused = 0;
            auto b = !bytes.empty() ? buffer(bytes.data(),bytes.size()) : buffer(&unused,sizeof(unused));
            sizes[i+1] = Word(bytes.size());
            [encoder setMeshBuffer:b offset:0 atIndex:i+1];
        }
        if (vs.mesh.physical.empty() || vs.mesh.physical.size()>128) fail("mesh_address_count");
        std::vector<Range> ranges;
        for (auto s : vs.mesh.physical) {
            if (!s.address || s.address%4 || s.data.empty() || s.data.size()>16 ||
                s.address>(Address{1}<<48)-s.data.size()) fail("mesh_address_extent");
            auto b = buffer(s.data.data(),s.data.size());
            if (!b.gpuAddress) fail("mesh_gpu_address");
            [encoder useResource:b usage:MTLResourceUsageRead stages:MTLRenderStageMesh];
            ranges.push_back({s.address,s.address+s.data.size(),b.gpuAddress,1,0});
        }
        std::ranges::sort(ranges,{},&Range::begin);
        for (size_t i=1;i<ranges.size();++i)
            if (ranges[i-1].end>ranges[i].begin) fail("mesh_address_overlap");
        const std::array<Word,4> header{1,Word(ranges.size()),sizeof(Range),0};
        sizes[table_index] = sizeof(header)+ranges.size()*sizeof(Range);
        std::vector<uint8_t> table(sizes[table_index]);
        std::memcpy(table.data(),header.data(),sizeof(header));
        std::memcpy(table.data()+sizeof(header),ranges.data(),ranges.size()*sizeof(Range));
        auto pages = buffer(table.data(),table.size());
        const std::array<Word,10> zero{};
        fault = buffer(zero.data(),sizeof(zero));
        const auto flat = std::ranges::find(bindings,CompiledBindingRole::flattened_srt,&CompiledBinding::role);
        if (flat==bindings.end() || flat->guest_descriptor.size()!=(packet.automatic ? 2u : 16u))
            fail("mesh_missing_srt");
        auto srt = buffer(flat->guest_descriptor.data(),flat->guest_descriptor.size()*sizeof(Word));
        [encoder setMeshBuffer:pages offset:0 atIndex:table_index];
        [encoder setMeshBuffer:fault offset:0 atIndex:table_index+1];
        [encoder setMeshBuffer:srt offset:0 atIndex:table_index+2];
        if (!packet.automatic) {
            const auto& data = bindings.back();
            if (data.role!=CompiledBindingRole::shader_data || data.binding!=62 ||
                data.guest_descriptor.size()!=34) fail("mesh_missing_shader_data");
            auto payload = buffer(data.guest_descriptor.data(),data.guest_descriptor.size()*sizeof(Word));
            [encoder setMeshBuffer:payload offset:0 atIndex:table_index+3];
        }
        [encoder setMeshBytes:sizes.data() length:(table_index+1)*sizeof(Word) atIndex:30];
    }
    void verify() const {
        const auto* words = static_cast<const Word*>(fault.contents);
        if (!words || words[0] || words[7] || words[8]) fail("mesh_shader_fault");
    }
};

struct MeshAttachments {
    IndexedPassResult finish(std::span<const Snapshot> current) const;
    IndexedMeshTargets plan;
    std::vector<id<MTLTexture>> textures;
    std::vector<MeshAddressTable> addresses;
    std::vector<uint8_t> initial;

    id<MTLRenderCommandEncoder> begin(id<MTLDevice> device, id<MTLCommandBuffer> commands,
                                      std::span<const Snapshot> current) {
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.renderTargetArrayLength = plan.depth;
        while (textures.size() < plan.targets.size()) {
            const auto format = plan.packed ? MTLPixelFormatRGB10A2Unorm : MTLPixelFormatRGBA16Float;
            auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                width:plan.width height:plan.height mipmapped:NO];
            desc.textureType = MTLTextureType2DArray;
            desc.arrayLength = plan.depth;
            desc.storageMode = MTLStorageModeShared;
            desc.usage = MTLTextureUsageRenderTarget;
            auto texture = [device newTextureWithDescriptor:desc];
            if (!texture) fail("mesh_target_allocation");
            auto linear = indexed_mesh_linear(plan,textures.size(),current);
            const size_t row = size_t(plan.width)*plan.pixel_bytes(), layer = row*plan.height;
            for (Word z=0;z<plan.depth;++z)
                [texture replaceRegion:MTLRegionMake2D(0,0,plan.width,plan.height) mipmapLevel:0 slice:z
                    withBytes:linear.data()+z*layer bytesPerRow:row bytesPerImage:layer];
            auto view = pass.colorAttachments[textures.size()];
            view.texture = texture;
            view.loadAction = MTLLoadActionLoad;
            view.storeAction = MTLStoreActionStore;
            if (textures.empty()) initial = std::move(linear);
            textures.push_back(texture);
        }
        auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
        if (!encoder) fail("mesh_encoder_setup");
        return encoder;
    }

    IndexedMeshDispatch bind(id<MTLDevice> device, id<MTLRenderCommandEncoder> encoder,
                             const IndexedDrawStep& draw, const IndexedStage& vs, const IndexedStage& ps,
                             std::span<const Snapshot> current) {
        const auto active = indexed_mesh_targets(draw,current);
        if (active.width!=plan.width || active.height!=plan.height || active.depth!=plan.depth ||
            active.packed!=plan.packed || active.targets.size()!=plan.targets.size()) fail("indexed_attachment_change");
        auto desc = [MTLMeshRenderPipelineDescriptor new];
        desc.meshFunction = vs.function;
        desc.fragmentFunction = ps.function;
        for (size_t i=0;i<active.targets.size();++i) {
            const auto& t = active.targets[i];
            if (t.color.address!=plan.targets[i].color.address || t.keys.address!=plan.targets[i].keys.address)
                fail("indexed_attachment_change");
            auto color = desc.colorAttachments[i];
            color.pixelFormat = textures[i].pixelFormat;
            if (t.additive) {
                color.blendingEnabled = YES;
                color.sourceRGBBlendFactor = color.sourceAlphaBlendFactor = MTLBlendFactorOne;
                color.destinationRGBBlendFactor = color.destinationAlphaBlendFactor = MTLBlendFactorOne;
            }
        }
        auto pipeline = [device newRenderPipelineStateWithMeshDescriptor:desc options:MTLPipelineOptionNone
            reflection:nil error:nil];
        if (!pipeline || pipeline.meshThreadExecutionWidth!=32) fail("unsupported_mesh_pipeline");
        const auto grid = indexed_mesh_dispatch(draw,vs.local,
            {65535,65535,65535,UINT32_MAX,Word(pipeline.maxTotalThreadsPerMeshThreadgroup)});
        [encoder setRenderPipelineState:pipeline];
        addresses.emplace_back().bind(device,encoder,vs,grid,draw.indices,current);
        return grid;
    }
};

IndexedPassResult MeshAttachments::finish(std::span<const Snapshot> current) const {
    for (const auto& address : addresses) address.verify();
    const size_t row = size_t(plan.width)*plan.pixel_bytes(), layer = row*plan.height;
    IndexedPassResult result;
    std::vector<uint8_t> bytes(layer*plan.depth);
    for (size_t slot=0;slot<textures.size();++slot) {
        auto texture = textures[slot];
        for (Word z=0;z<plan.depth;++z)
            [texture getBytes:bytes.data()+z*layer bytesPerRow:row bytesPerImage:layer
                fromRegion:MTLRegionMake2D(0,0,plan.width,plan.height) mipmapLevel:0 slice:z];
        auto writes = indexed_mesh_writeback(plan,slot,current,bytes);
        for (auto& r : writes) result.writes.push_back(std::move(r));
        // Report the primary color attachment only, as for vertex draws.
        if (!slot) {
            std::set<uint64_t> colors;
            for (size_t i=0;i<bytes.size();i+=plan.pixel_bytes()) {
                result.changed_pixels += std::memcmp(bytes.data()+i,initial.data()+i,plan.pixel_bytes())!=0;
                if (colors.size()<256) {
                    uint64_t value{};
                    std::memcpy(&value,bytes.data()+i,plan.packed ? 4 : 6);
                    if (plan.packed) value &= 0x3fffffffu;
                    colors.insert(value);
                }
            }
            result.distinct_rgb = colors.size();
        }
    }
    return result;
}
