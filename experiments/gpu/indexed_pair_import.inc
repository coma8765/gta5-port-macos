// Included by compiled_artifact.mm to share its bounded file reader,
// reflection parser, SPIR-V checks and artifact tracking.
namespace ps5::gpu {
namespace {
void check_indexed_abi(const CompiledModule& module, NSDictionary* abi) {
    const bool vertex = module.stage == CompiledStage::vertex;
    const auto resources = array(abi[@"resources"],16);
    if (![(vertex ? @"vertex_main" : @"fragment_main") isEqual:abi[@"entry_point"]] ||
        resources.count != module.bindings.size() || module.physical_addresses ||
        module.runtime_abi != 14 || module.push_offset || module.physical_address_abi ||
        module.runtime_image_count || !module.specialization.empty())
        fail("indexed_pair_stage_abi");
    std::set<Word> bindings;
    std::set<std::pair<CompiledBindingKind,Word>> slots;
    auto reserve = [&](CompiledBindingKind kind, Word index, Word count, Word limit) {
        if (index >= limit || count > limit-index) fail("indexed_pair_slot_range");
        for (Word i = 0; i < count; ++i)
            if (!slots.emplace(kind,index+i).second) fail("indexed_pair_slot_collision");
    };
    using Kind = CompiledBindingKind;
    using Role = CompiledBindingRole;
    bool sizes = false;
    for (id item in resources) {
        const auto r = object(item);
        const auto binding = word(r[@"binding"]);
        const auto b = std::ranges::find(module.bindings,binding,&CompiledBinding::binding);
        if (word(r[@"set"]) || !bindings.insert(binding).second || b == module.bindings.end() ||
            b->descriptor_set || b->count > 128 || word(r[@"count"]) != b->count)
            fail("indexed_pair_binding_mismatch");
        const auto index = word(r[@"metal_index"]);
        const bool size = boolean(r[@"needs_byte_size"]);
        if (b->kind == Kind::storage_buffer && b->role == Role::guest_buffers &&
            [@"storage_buffer" isEqual:r[@"type"]]) {
            // The exporter can leave read_only unset. Match the binder's
            // per-element proof of no stores or atomics.
            if (b->buffer_written != std::vector<bool>(b->count,false) ||
                b->buffer_atomic != b->buffer_written) fail("indexed_pair_storage_access");
            sizes |= size;
            reserve(b->kind,index,b->count,31);
        } else if (!vertex && !size && b->kind == Kind::sampled_image && b->role == Role::guest_images &&
                   [@"sampled_image" isEqual:r[@"type"]] && [@"float" isEqual:r[@"sample_scalar"]] &&
                   ((b->image_shape == 1 && [@"2d" isEqual:r[@"shape"]]) ||
                    (b->image_shape == 2 && [@"2d_array" isEqual:r[@"shape"]]))) {
            reserve(b->kind,index,b->count,128);
        } else if (!vertex && !size && b->kind == Kind::sampler && b->role == Role::guest_samplers &&
                   [@"sampler" isEqual:r[@"type"]]) {
            reserve(b->kind,index,b->count,16);
        } else fail("indexed_pair_binding_mismatch");
        if (b->kind != Kind::storage_buffer && (!b->buffer_written.empty() || !b->buffer_atomic.empty()))
            fail("indexed_pair_storage_access");
        const size_t stride = b->kind == Kind::sampled_image ? 8 : 4;
        if (b->guest_descriptor.size() != stride*b->count) fail("indexed_pair_descriptor_size");
        for (size_t i = 0; i < b->guest_descriptor.size(); i += stride) {
            const auto d = std::span(b->guest_descriptor).subspan(i,stride);
            if (b->kind == Kind::sampled_image && b->image_shape == 2 && (d[3]>>28)!=13)
                fail("indexed_pair_binding_mismatch");
            if (std::ranges::all_of(d,[](Word v){return !v;}) ||
                (b->kind == Kind::storage_buffer && !d[0] && !(d[1]&65535)))
                fail("indexed_pair_empty_descriptor");
        }
    }
    if (sizes) reserve(Kind::storage_buffer,word(abi[@"buffer_size_table_index"]),1,31);
    else if (abi[@"buffer_size_table_index"] != NSNull.null) fail("indexed_pair_size_table");
    if (abi[@"push_constant"] != NSNull.null) {
        auto push = object(abi[@"push_constant"]);
        reserve(Kind::storage_buffer,word(push[@"metal_index"]),1,31);
        const auto bytes = word(push[@"declared_bytes"]);
        if (!bytes || bytes > 65536 || bytes != 4ull*word(push[@"dwords"]) ||
            module.push_constants.empty() || module.push_constants.size() > bytes)
            fail("indexed_pair_push_layout");
    }
}

NSDictionary* indexed_identity(const SubmissionCapture& capture, const IndexedPairRequest& r, size_t limit) {
    const auto& p = r.index;
    if (capture.origin != Origin::live || !capture.commands.address || r.offset >= capture.commands.words.size() ||
        r.ordinal >= limit || p.automatic || p.predicated || !p.count || !p.instances ||
        (p.width != 2 && p.width != 4) || p.bytes != uint64_t(p.count)*p.width)
        fail("invalid_indexed_pair_request");
    std::vector<Snapshot> memory;
    for (const auto& resource : capture.resources) memory.push_back({resource.address,resource.bytes});
    const auto indices = resource_range(p.address,p.bytes,memory);
    Word minimum = UINT32_MAX, maximum = 0;
    for (size_t i = 0; i < indices.size(); i += p.width) {
        Word value = 0;
        std::memcpy(&value,indices.data()+i,p.width);
        if (value > UINT32_MAX-r.base_vertex) fail("indexed_pair_vertex_overflow");
        minimum = std::min(minimum,value+r.base_vertex);
        maximum = std::max(maximum,value+r.base_vertex);
    }
    return @{@"queue":@(capture.queue_id), @"sequence":@(capture.sequence),
        @"segment_address":@(capture.commands.address), @"ordinal":@(r.ordinal),
        @"packet_word_offset":@(r.offset), @"index_address":@(p.address), @"index_count":@(p.count),
        @"first_index":@(p.first), @"index_width":@(p.width), @"instance_count":@(p.instances),
        @"base_vertex":@(r.base_vertex), @"minimum_vertex":@(minimum), @"maximum_vertex":@(maximum)};
}
}

static IndexedPair import_checked_pair(const SubmissionCapture& capture, const IndexedPairRequest& request,
                                const std::filesystem::path& root, const IndexedManifestHash& pin, size_t limit) {
    @autoreleasepool {
        const auto hash = digest(encode_submission(capture));
        const auto identity = indexed_identity(capture,request,limit);
        const auto dir = root / ("pair"+std::to_string(request.ordinal));
        auto path = [&](const std::string& name) {
            auto file = dir / name;
            if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(file)))
                fail("invalid_indexed_pair_file");
            return file;
        };
        const auto bytes = read(path("manifest.json").c_str());
        if (content_hash(bytes) != pin) fail("indexed_pair_manifest_mismatch");
        const auto manifest = json_bytes(bytes);
        if (manifest.count != 8) fail("invalid_indexed_pair_manifest");
        auto load = [&](CompiledStage kind, Address entry, IndexedTranslation& translation) {
            const std::string name = kind == CompiledStage::vertex ? "vertex" : "fragment";
            auto expected = [&](const char* suffix) -> NSString* {
                id value = manifest[[NSString stringWithUTF8String:(name+suffix).c_str()]];
                if (![value isKindOfClass:NSString.class] || [value length] != 64)
                    fail("invalid_indexed_pair_manifest");
                return value;
            };
            auto checked = [&](const char* suffix) {
                auto data = read(path(name+suffix).c_str());
                if (![digest(data) isEqual:expected(suffix)]) fail("indexed_pair_artifact_mismatch");
                return data;
            };
            auto input = stage(hash,kind,path(name+".spv").c_str(),path(name+".json").c_str(),
                               expected(".json"),{},identity,&request);
            if (input.module.guest_entry != entry || ![digest(input.module.spirv) isEqual:expected(".spv")])
                fail("indexed_pair_program_mismatch");
            translation.abi = checked(".abi.json");
            check_indexed_abi(input.module,json_bytes(translation.abi));
            translation.source = checked(".metal");
            return std::move(input.module);
        };
        IndexedPair result{};
        auto vertex = load(CompiledStage::vertex,request.vertex_entry,result.vertex);
        auto fragment = load(CompiledStage::fragment,request.fragment_entry,result.fragment);
        result.draw = {capture.queue_id,capture.sequence,Word(request.offset),request.base_vertex,
                       request.index.count,std::move(vertex),std::move(fragment)};
        return result;
    }
}

IndexedPair import_indexed_pair(const SubmissionCapture& capture, const IndexedPairRequest& request,
                                const std::filesystem::path& root, const IndexedManifestHash& pin) {
    return import_checked_pair(capture,request,root,pin,256);
}

// Internal entry point for the IPW1 compiler job only.
IndexedPair import_indexed_window(const SubmissionCapture& capture, const IndexedPairRequest& request,
                                 const std::filesystem::path& root, const IndexedManifestHash& pin) {
    return import_checked_pair(capture,request,root,pin,4096);
}

}

namespace ps5::gpu {
IndexedFunctions indexed_pair_functions(id<MTLDevice> device, const IndexedPair& pair) {
    @autoreleasepool {
        if (!device.hasUnifiedMemory) fail("indexed_pair_device");
        auto options = [MTLCompileOptions new];
        if (@available(macOS 15, *)) options.mathMode = MTLMathModeSafe;
#if __MAC_OS_X_VERSION_MIN_REQUIRED < 150000
        else options.fastMathEnabled = NO;
#endif
        auto build = [&](const IndexedTranslation& t, NSDictionary* abi, MTLFunctionType type) {
            auto source = [[NSString alloc] initWithBytes:t.source.data() length:t.source.size()
                                                encoding:NSUTF8StringEncoding];
            if (!source || std::ranges::find(t.source,0) != t.source.end()) fail("indexed_pair_source");
            auto lib = [device newLibraryWithSource:source options:options error:nil];
            auto function = [lib newFunctionWithName:abi[@"entry_point"]];
            if (!function || function.functionType != type || function.functionConstantsDictionary.count)
                fail("indexed_pair_function");
            return function;
        };
        auto vs = json_bytes(pair.vertex.abi), ps = json_bytes(pair.fragment.abi);
        return {build(pair.vertex,vs,MTLFunctionTypeVertex),build(pair.fragment,ps,MTLFunctionTypeFragment),vs,ps};
    }
}
}
