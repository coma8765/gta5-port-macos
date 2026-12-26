// Included in compiled_artifact.mm to share the trusted-pack reader, digest
// checks, stage reflection and Metal setup with indexed graphics.
namespace {
struct GridArtifacts {
    StageInput input;
    IndexedGridLaunch launch;
    std::vector<uint8_t> msl;
    NSDictionary* abi;
    std::vector<bool> active;
    std::vector<IndexedComputeAccess> accesses;
    IndexedComputeBuffers buffers;
    std::optional<IndexedComputeImage> image;
    std::vector<IndexedGridImage> images;
    std::vector<bool> sampler_active;
    IndexedGridViews views;
    std::vector<std::array<Word,4>> samplers;
    std::vector<Word> flat;
    std::vector<Word> extents;
    std::optional<std::array<Word,8>> image_words;
    std::array<Word,32> push{};
};

GridArtifacts load_grid_artifacts(const SubmissionCapture& capture, NSString* hash, const GridStep& grid,
        IndexedStreamPosition position, std::span<const Snapshot> memory, const std::filesystem::path& dir) {
    const auto manifest = json_file((dir / "manifest.json").c_str());
    if (manifest.count != 4) fail("invalid_indexed_manifest");
    auto expected = [&](NSString* key) -> NSString* {
        id value = manifest[key];
        if (![value isKindOfClass:NSString.class] || [value length] != 64) fail("invalid_indexed_manifest");
        return value;
    };
    GridArtifacts a{};
    NSDictionary* fields = nil;
    a.input = stage(hash,CompiledStage::compute,(dir/"compute.spv").c_str(),(dir/"compute.json").c_str(),
                    expected(@"compute.json"),{},nullptr,position,&fields);
    const auto& m = a.input.module;
    a.msl = read((dir/"compute.metal").c_str());
    const auto abi = read((dir/"compute.abi.json").c_str());
    if (![digest(a.msl) isEqual:expected(@"compute.metal")] ||
        ![digest(m.spirv) isEqual:expected(@"compute.spv")] ||
        ![digest(abi) isEqual:expected(@"compute.abi.json")]) fail("indexed_grid_hash");
    a.abi = json_bytes(abi);
    const auto program = bind_indexed_program(capture.resources,grid);
    const auto dispatch = object(fields[@"dispatch"]);
    if (a.input.queue != capture.queue_id || a.input.sequence != capture.sequence ||
        a.input.offset != grid.offset || program.entry != m.guest_entry || m.physical_addresses ||
        m.runtime_abi != 14 || m.runtime_image_count || m.push_offset ||
        ![@"compute_main" isEqual:a.abi[@"entry_point"]])
        fail("indexed_grid_identity");
    a.launch = indexed_grid_launch(grid,words(dispatch[@"groups"]),words(dispatch[@"local"]),
        words(a.abi[@"local"]),word(dispatch[@"control"]),word(dispatch[@"group_multiplier"]),
        word(dispatch[@"host_subgroup_size"]),boolean(dispatch[@"full_subgroups"]),
        boolean(dispatch[@"thread_limit"]));
    auto reg = [&](Word index) {
        auto value = register_value(grid.registers,index);
        if (!value) fail("missing_indexed_compute_user");
        return *value;
    };
    const Word count = (reg(0x2e13)>>1)&31;
    if (m.shader_data_user_words.size()!=count || m.memory_offset_dword!=count ||
        m.shader_data_dwords < count || m.shader_data_dwords > a.push.size() ||
        m.push_constants.size()!=m.shader_data_dwords*4) fail("invalid_grid_push_data");
    std::memcpy(a.push.data(),m.push_constants.data(),m.push_constants.size());
    for (Word i=0; i<count; ++i)
        if (m.shader_data_user_words[i]!=i || a.push[i]!=reg(0x2e40+i)) fail("indexed_grid_user_mismatch");
    for (size_t i=count; i<a.push.size(); ++i)
        if (a.push[i]) fail("unsupported_grid_push_offset");

    a.active = flags(dispatch[@"buffer_active"]);
    const auto raw = words(dispatch[@"original_descriptors"]);
    if (a.active.empty() || a.active.size()>29 || raw.size()!=4*a.active.size())
        fail("invalid_compute_activity");
    const auto image_active=flags(dispatch[@"image_active"]);
    const auto flat_active=flags(dispatch[@"flattened_srt_active"]);
    a.sampler_active=flags(dispatch[@"sampler_active"]);
    auto& image = a.image_words;
    const auto layout = captured_compute_layout(program.header_address,program.header);
    const bool mixed = layout && layout->words && (!layout->images.empty() || !layout->direct_images.empty());
    for (id item : array(fields[@"bindings"])) {
        const auto b = object(item);
        if (word(b[@"set"])) fail("indexed_grid_descriptor_set");
        const auto role = static_cast<CompiledBindingRole>(word(b[@"role"]));
        const auto descriptor = words(b[@"guest_descriptor"]);
        const auto kind = static_cast<CompiledBindingKind>(word(b[@"kind"]));
        const auto slot = word(b[@"binding"]);
        const auto n = word(b[@"count"]);
        if (mixed && role == CompiledBindingRole::guest_images) {
            const bool storage = kind==CompiledBindingKind::storage_image;
            if ((!storage && kind!=CompiledBindingKind::sampled_image) ||
                (storage && boolean(b[@"read_only"])) || n>16-a.images.size() || descriptor.size()!=8*n)
                fail("invalid_compute_images");
            for (Word i=0;i<n;++i) {
                IndexedGridImage request{slot,{},storage};
                std::copy_n(descriptor.begin()+8*i,8,request.descriptor.begin());
                if (!image_active.empty()) {
                    if (a.images.size()>=image_active.size()) fail("invalid_grid_activity");
                    request.active=image_active[a.images.size()];
                }
                a.images.push_back(request);
            }
            continue;
        }
        if (mixed && role==CompiledBindingRole::guest_samplers) {
            if (kind!=CompiledBindingKind::sampler || slot!=57 || n>16 || descriptor.size()!=4*n)
                fail("invalid_compute_samplers");
            a.samplers.resize(n);
            for (Word i=0;i<n;++i) std::copy_n(descriptor.begin()+4*i,4,a.samplers[i].begin());
            continue;
        }
        if (role == CompiledBindingRole::guest_images) {
            if (image || boolean(b[@"read_only"]) || kind != CompiledBindingKind::storage_image || descriptor.size()!=8 || n!=1)
                fail("unsupported_compute_image");
            image.emplace();
            std::ranges::copy(descriptor,image->begin());
            continue;
        }
        if (kind != CompiledBindingKind::storage_buffer) fail("unsupported_compute_binding");
        if (role == CompiledBindingRole::fault_buffer && slot==60 && n==1 && descriptor.empty())
            continue; // Only an unreferenced fault slot is permitted by the ABI check below.
        if (role == CompiledBindingRole::flattened_srt && slot==61 && n==1 && !descriptor.empty()) {
            a.flat = descriptor;
            continue;
        }
        const auto reads = flags(b[@"buffer_read"]), writes = flags(b[@"buffer_written"]);
        const auto atomic = flags(b[@"buffer_atomic"]);
        const auto extents = words(b[@"buffer_extent"]), bounds = words(b[@"buffer_read_bound"]);
        if (role!=CompiledBindingRole::guest_buffers || slot || n!=a.active.size() ||
            reads.size()!=n || writes.size()!=n || atomic.size()!=n || descriptor.size()!=raw.size() ||
            extents.size()!=n || bounds.size()!=n)
            fail("unsupported_compute_binding");
        for (Word i=0; i<n; ++i) {
            IndexedComputeAccess access{{},reads[i],writes[i]};
            std::copy_n(raw.begin()+4*i,4,access.descriptor.begin());
            auto encoded = access.descriptor;
            const auto first = descriptor.begin()+4*i;
            if (!std::equal(encoded.begin(),encoded.end(),first)) {
                if (!access.read || access.written || atomic[i]) fail("indexed_compute_normalization");
                access.specialized = true;
                encoded[1] &= ~0x40000000u;
                encoded[3] = 0;
                if (!std::equal(encoded.begin(),encoded.end(),first)) fail("indexed_compute_normalization");
            }
            if (a.active[i]) {
                if (atomic[i] && !access.written) fail("invalid_compute_atomic");
                if (access.written && boolean(b[@"read_only"])) fail("readonly_grid_write");
                const Address bytes = Address(encoded[1]>>16)*encoded[2];
                // Dynamic vector stores can span fewer records at runtime.
                // Preserve the actual V# length in the size table and guard
                // the unused tail of a final, partially populated vector.
                if (!extents[i] || bounds[i]>bytes || bounds[i]>extents[i] ||
                    (extents[i]>bytes && (access.read || atomic[i] || extents[i]>16)))
                    fail("invalid_grid_buffer_extent");
                a.extents.push_back(extents[i]);
                a.accesses.push_back(access);
            } else if (access.descriptor != std::array<Word,4>{}) fail("invalid_compute_activity");
        }
    }
    a.buffers = resolve_indexed_compute_buffers(capture,grid,memory,a.accesses,mixed);
    if (mixed) {
        a.views = resolve_grid_views(capture,grid,memory,a.buffers,a.images);
        if (!image_active.empty() || !flat_active.empty() || !a.sampler_active.empty()) {
            if (image_active.size()!=a.images.size() || flat_active.size()!=a.flat.size() ||
                a.sampler_active.size()!=a.samplers.size()) fail("invalid_grid_activity");
        }
        validate_grid_table(*layout,a.buffers,memory,a.flat,a.samplers,grid.offset,flat_active,a.sampler_active);
    }
    if (image) a.image = resolve_indexed_compute_image(capture,grid,memory,a.buffers,*image);
    return a;
}

id<MTLComputePipelineState> grid_pipeline(id<MTLDevice> device, const GridArtifacts& a) {
    NSString* text = [[NSString alloc] initWithBytes:a.msl.data() length:a.msl.size() encoding:NSUTF8StringEncoding];
    if (!text) fail("invalid_indexed_translation");
    auto options = [MTLCompileOptions new];
    if (@available(macOS 15, *)) options.mathMode = MTLMathModeSafe;
    else fail("indexed_math_mode_unavailable");
    auto library = [device newLibraryWithSource:text options:options error:nil];
    auto raw = native_metal::resolve(device,library,@"compute_main",MTLFunctionTypeKernel);
    if (!raw) fail("indexed_grid_compile");
    auto constants = [MTLFunctionConstantValues new];
    // Cross can remove unused constants. Every surviving one must be
    // specialized from the exact recompile request, never a guessed value.
    for (MTLFunctionConstant* c in raw.functionConstantsDictionary.allValues) {
        const auto& specs = a.input.module.specialization;
        auto it = std::ranges::find(specs,c.index,&CompiledSpecialization::id);
        if (it == specs.end() || c.type != MTLDataTypeUInt) fail("unsupported_grid_specialization");
        [constants setConstantValue:&it->value type:c.type atIndex:c.index];
    }
    auto fn = [library newFunctionWithName:@"compute_main" constantValues:constants error:nil];
    if (!fn || fn.functionType != MTLFunctionTypeKernel) fail("indexed_grid_specialization");
    auto pipeline = [device newComputePipelineStateWithFunction:fn error:nil];
    if (!pipeline || !a.launch.fits(pipeline.threadExecutionWidth,
            pipeline.maxTotalThreadsPerThreadgroup,device.maxThreadsPerThreadgroup.width))
        fail("unsupported_grid_pipeline");
    return pipeline;
}

std::vector<Resource> dispatch_grid(const GridArtifacts& a, const GridStep& grid, std::span<const Snapshot> memory) {
    auto device = MTLCreateSystemDefaultDevice();
    if (!device || !device.hasUnifiedMemory) fail("indexed_uma_required");
    const auto abi = a.abi;
    const auto push = object(abi[@"push_constant"]);
    if (word(push[@"metal_index"]) || word(push[@"declared_bytes"])!=128 || word(push[@"dwords"])!=32 ||
        word(abi[@"buffer_size_table_index"])!=30) fail("unsupported_grid_abi");
    std::array<id<MTLBuffer>,31> bound{};
    std::array<Word,31> lengths{};
    std::vector<id<MTLBuffer>> data;
    const auto allocate = [&](const void* bytes, size_t length) {
        auto result = [device newBufferWithBytes:bytes length:length options:MTLResourceStorageModeShared];
        if (!result) fail("indexed_grid_allocation");
        return result;
    };
    for (size_t i=0; i<a.buffers.buffers.size(); ++i) {
        const auto bytes = a.buffers.buffers[i].bytes;
        if (a.extents[i] <= bytes.size()) data.push_back(allocate(bytes.data(),bytes.size()));
        else {
            std::array<uint8_t,16> tail;
            tail.fill(0xa5);
            std::ranges::copy(bytes,tail.begin());
            data.push_back(allocate(tail.data(),tail.size()));
        }
    }
    // Inactive entries have no guest address. The Metal argument must be
    // bound, but arrayLength must see zero and no bytes can be published.
    std::array<uint8_t,16> guard{};
    guard.fill(0xa5);
    id<MTLBuffer> inactive = nil;
    bool sized = false, flat = false, image = false;
    std::array<id<MTLTexture>,32> textures{};
    std::array<id<MTLSamplerState>,16> samplers{};
    std::vector<id<MTLTexture>> outputs(a.views.outputs.size());
    std::set<Word> reflected;
    size_t image_count = 0, sampler_count = 0;
    for (id item : array(abi[@"resources"],32)) {
        const auto b = object(item);
        const Word slot = word(b[@"binding"]), index = word(b[@"metal_index"]), n = word(b[@"count"]);
        if (word(b[@"set"]) || !n) fail("indexed_grid_slot");
        auto it = std::ranges::find(a.input.module.bindings,slot,&CompiledBinding::binding);
        if (it==a.input.module.bindings.end() || n!=it->count) fail("indexed_grid_binding");
        if (!a.images.empty() && it->role==CompiledBindingRole::guest_images) {
            const bool storage = it->kind==CompiledBindingKind::storage_image;
            NSString* shape = slot==42 || slot==7 ? @"3d" : slot==39 || slot==4 ? @"2d_array" : @"2d";
            NSString* scalar = slot==10 ? @"uint" : @"float";
            if (![shape isEqual:b[@"shape"]] || (!storage && ![scalar isEqual:b[@"sample_scalar"]]) ||
                ![(storage ? @"storage_image" : @"sampled_image") isEqual:b[@"type"]] ||
                boolean(b[@"needs_byte_size"]) || (storage && word(b[@"format"])) ||
                !reflected.insert(slot).second || index>=textures.size() || n>textures.size()-index)
                fail("invalid_grid_texture_slot");
            Word element=0;
            size_t output=0;
            for (const auto& view : a.images) {
                if (view.binding==slot) {
                    if (element>=n || textures[index+element]) fail("indexed_grid_slot_alias");
                    auto& texture=textures[index+element++];
                    if (storage) {
                        const auto& plane=a.views.outputs.at(output);
                        const bool twoD = plane.two_dimensional();
                        if (slot!=(plane.volume ? 42 : twoD ? 38 : 39)) fail("invalid_grid_storage_shape");
                        const auto format=compute_texture_detail::layout(plane).format;
                        NSString* expectedScalar = format==MTLPixelFormatR32Float ? @"float" : @"uint";
                        if (![expectedScalar isEqual:b[@"sample_scalar"]]) fail("invalid_grid_storage_scalar");
                        texture=indexed_compute_texture(device,plane);
                        outputs.at(output)=texture;
                    } else if (!view.active) {
                        texture=inactive_sampled_2d(device);
                    } else texture=indexed_grid_sampled(device,view.descriptor,memory,slot);
                    const auto expected = slot==42 || slot==7 ? MTLTextureType3D :
                        slot==39 || slot==4 ? MTLTextureType2DArray : MTLTextureType2D;
                    if (!texture || texture.textureType!=expected) fail("indexed_grid_texture_shape");
                }
                if (view.storage) ++output;
            }
            if (element!=n) fail("indexed_grid_texture_count");
            image_count+=n;
            continue;
        }
        if (!a.images.empty() && it->role==CompiledBindingRole::guest_samplers) {
            if (slot!=57 || ![@"sampler" isEqual:b[@"type"]] || boolean(b[@"needs_byte_size"]) ||
                n!=a.samplers.size() || sampler_count || index>=samplers.size() || n>samplers.size()-index)
                fail("invalid_grid_sampler_slot");
            for (Word i=0;i<n;++i) {
                samplers[index+i]=!a.sampler_active.empty() && !a.sampler_active[i] ?
                    [device newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]] :
                    indexed_grid_sampler(device,a.samplers[i]);
                if (!samplers[index+i]) fail("indexed_grid_sampler_allocation");
            }
            sampler_count=n;
            continue;
        }
        if ([@"storage_image" isEqual:b[@"type"]]) {
            if (!a.image || image || n!=1 || index || it->role!=CompiledBindingRole::guest_images ||
                (a.image->layout==IndexedComputeImage::Layout::linear_rg16_array && slot!=39) ||
                (a.image->layout==IndexedComputeImage::Layout::tiled_z16_array && slot!=32) ||
                boolean(b[@"needs_byte_size"]) || word(b[@"format"]) ||
                ![(a.image->volume ? @"3d" : @"2d_array") isEqual:b[@"shape"]] ||
                ![((a.image->layout==IndexedComputeImage::Layout::tiled_z16_array ||
                    compute_texture_detail::layout(*a.image).format == MTLPixelFormatR32Float) ?
                   @"float" : @"uint") isEqual:b[@"sample_scalar"]])
                fail("indexed_grid_image_slot");
            image = true;
            continue;
        }
        if (![@"storage_buffer" isEqual:b[@"type"]] || !index || index>=30 || n>30-index)
            fail("indexed_grid_slot");
        for (Word j=0; j<n; ++j) if (bound[index+j]) fail("indexed_grid_slot_alias");
        if (slot==61 && !a.flat.empty() && !flat && n==1 && !boolean(b[@"needs_byte_size"])) {
            bound[index] = allocate(a.flat.data(),a.flat.size()*4);
            flat = true;
            continue;
        }
        if (slot || n!=a.active.size()) fail("unsupported_grid_runtime_slot");
        sized |= boolean(b[@"needs_byte_size"]);
        // Different element views of one logical array use the same
        // allocation at each occurrence, including read/write aliases.
        size_t live = 0;
        for (Word j=0; j<n; ++j) {
            if (a.active[j]) {
                auto buffer = data.at(live);
                bound[index+j] = buffer;
                lengths[index+j] = Word(a.buffers.buffers.at(live++).bytes.size());
            } else {
                if (!inactive) inactive = allocate(guard.data(),guard.size());
                bound[index+j] = inactive;
            }
        }
    }
    if (!sized || flat!=!a.flat.empty() || image!=a.image.has_value() ||
        image_count!=a.images.size() || sampler_count!=a.samplers.size()) fail("missing_grid_binding");
    auto pipeline = grid_pipeline(device,a);
    id<MTLTexture> texture = image ? indexed_compute_texture(device,*a.image) : nil;
    auto queue = [device newCommandQueue];
    auto commands = [queue commandBuffer];
    auto encoder = [commands computeCommandEncoder];
    if (!encoder) fail("indexed_grid_encoder");
    [encoder setComputePipelineState:pipeline];
    [encoder setBytes:a.push.data() length:sizeof(a.push) atIndex:0];
    for (Word j=1; j<30; ++j) if (bound[j]) [encoder setBuffer:bound[j] offset:0 atIndex:j];
    [encoder setBytes:lengths.data() length:sizeof(lengths) atIndex:30];
    if (texture) [encoder setTexture:texture atIndex:0];
    for (size_t i=0;i<textures.size();++i) if (textures[i]) [encoder setTexture:textures[i] atIndex:i];
    for (size_t i=0;i<samplers.size();++i) if (samplers[i]) [encoder setSamplerState:samplers[i] atIndex:i];
    [encoder dispatchThreadgroups:MTLSizeMake(grid.x,grid.y,grid.z) threadsPerThreadgroup:MTLSizeMake(a.launch.threads_x,1,1)];
    [encoder endEncoding];
    [commands commit];
    [commands waitUntilCompleted];
    if (commands.status!=MTLCommandBufferStatusCompleted) fail("indexed_grid_execution");
    if (inactive && std::memcmp(inactive.contents,guard.data(),guard.size())) fail("inactive_grid_write");
    std::vector<Resource> results;
    for (size_t i=0; i<data.size(); ++i) {
        const auto& view = a.buffers.buffers.at(i);
        const auto* bytes = static_cast<const uint8_t*>(data[i].contents);
        for (size_t j=view.bytes.size(); j<data[i].length; ++j)
            if (bytes[j]!=0xa5) fail("indexed_grid_overrun");
        if (a.accesses[i].written) results.push_back({view.address,{bytes,bytes+view.bytes.size()}});
        else if (std::memcmp(bytes,view.bytes.data(),view.bytes.size())) fail("unexpected_grid_write");
    }
    if (texture) results.push_back(indexed_texture_result(texture,*a.image));
    // Each binding names one writable level, but retirement replaces the
    // entire acquired backing once. Scatter only active texels, including
    // when multiple levels share the same tail block.
    struct MipWrite { size_t result; const uint8_t* source; Word levels; };
    std::map<Address,MipWrite> mip_writes;
    for (size_t i=0;i<outputs.size();++i) {
        const auto& plane = a.views.outputs[i];
        if (plane.layout == IndexedComputeImage::Layout::tiled_r16_mip) {
            const auto linear = indexed_texture_linear_result(outputs[i],plane);
            auto [it,first] = mip_writes.try_emplace(plane.range.address,
                MipWrite{results.size(),plane.bytes.data(),0});
            auto& write = it->second;
            const Word bit = 1u << plane.level; // validated by layout()
            if (write.source != plane.bytes.data() || (write.levels & bit))
                fail("indexed_grid_mip_alias");
            write.levels |= bit;
            if (first) results.push_back({plane.range.address,{plane.bytes.begin(),plane.bytes.end()}});
            indexed_storage_overlay(plane,linear,results.at(write.result).bytes);
            continue;
        }
        auto planes=indexed_texture_results(outputs[i],plane);
        for (auto& r : planes) results.push_back(std::move(r));
    }
    return results;
}
}

std::vector<Resource> replay_indexed_grid(const SubmissionCapture& capture, std::span<const uint8_t> identity,
        const GridStep& grid, IndexedStreamPosition position, std::span<const Snapshot> current, const char* pack,
        IndexedGridHazards& hazards, IndexedGridProof& proof) {
    @autoreleasepool {
        if (!pack || !position.segment || identity.empty()) fail("missing_indexed_stream_position");
        auto dir = std::filesystem::path(pack)/("grid"+std::to_string(position.ordinal));
        const auto a = load_grid_artifacts(capture,digest(identity),grid,position,current,dir);
        hazards.validate(a.buffers,a.image,grid.offset,a.views);
        auto writes = dispatch_grid(a,grid,current);
        proof = {grid.offset,a.accesses,a.image_words,a.images};
        return writes;
    }
}
