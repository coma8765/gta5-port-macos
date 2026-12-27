#pragma once

#include "gpu/indexed_mesh_targets.hpp"

// Private first_draw adapter. The capture and linked stage storage outlive
// both calls to Recompile, including the borrowed guest-memory views.
namespace {
ProgramObservation indexed_program(const SubmissionCapture& capture, const ps5::gpu::IndexedDrawStep& draw,
                                   ps5::gpu::IndexedProgramStage stage) {
    const auto p = ps5::gpu::bind_indexed_program(capture.resources, draw, stage);
    return {p.entry, p.code_address, p.code.size(), p.header_address, p.header.size(),
            &find_resource(capture, p.header_address), &find_resource(capture, p.code_address)};
}

// Byte sizes of the plain RDNA IrBufferFormat entries, before conversion
// to floating-point or integer shader inputs. Reject non-buffer formats.
Word attribute_size(Word format) {
    if (!format || format > 77) throw std::runtime_error("unsupported_indexed_buffer_format");
    if (format <= 6) return 1;
    if (format <= 19) return 2;
    if (format <= 61) return 4;
    if (format <= 71) return 8;
    return format <= 74 ? 12 : 16;
}

ShaderVertexStageInfo indexed_vertex(const SubmissionCapture& capture, const PairPrograms& programs,
                                     const IndexedSelection& draw, std::span<const ps5::gpu::Snapshot> memory) {
    // AnyPS5 7251c7a8 ShaderInputState.cpp::DecodeVertexStageInfo. Each
    // semantic can modify the format and byte offset of the same raw V#.
    ShaderVertexStageInfo info{};
    info.paClVsOutCntl = require_context(draw, 0x207);
    const bool mesh = programs.linked[0].binary.stage == ShaderStage::Mesh;
    if (draw.step.indices.automatic || mesh) {
        const auto layout = ps5::gpu::indexed_fetch_layout(programs.vertex.header,
            programs.vertex.header_resource->bytes, true);
        if (!layout) throw std::runtime_error(draw.step.indices.automatic ?
            "invalid_automatic_vertex_layout" : "invalid_mesh_vertex_layout");
        if (layout->semantics.empty()) return info;
        if (mesh)
            throw std::runtime_error("unsupported_mesh_fetch_table");
    }
    if (!mesh && !draw.step.indices.automatic && draw.segment_address) {
        // DecodeVertexStageInfo returns no fixed attributes when the
        // attribute pointer is absent. For direct indexed streams prove
        // that all direct slots are unbound and no semantics are declared.
        const auto& p = programs.vertex;
        const auto shader = read_header<Shader>(p,reinterpret_cast<const void*>(p.header));
        if (shader.type==2 && !shader.num_input_semantics) {
            const auto u = read_header<ShaderUserData>(p,shader.user_data);
            if (!u.eud_size_dw && !u.srt_size_dw &&
                u.direct_resource_count==ShaderRegs::AGC_DIRECT_RESOURCE_TYPE_COUNT) {
                const auto direct = read_header_array<uint16_t>(p,u.direct_resource_offset,u.direct_resource_count);
                if (std::ranges::all_of(direct,[](auto v) { return v==ShaderRegs::AGC_ILLEGAL_DIRECT_OFFSET; }))
                    return info;
            }
        }
    }
    const auto tables = vertex_tables(programs.vertex, programs.vertex_users, memory);
    auto address = [](Address base, Address bytes) {
        if (!base || base % 4) throw std::runtime_error("invalid_vertex_table");
        ps5::gpu::check_resource_range(base, bytes);
    };
    address(tables.attrib_table, 4);
    address(tables.buffer_table, 16);
    info.fetchEmbedded = true;
    info.fetchAttribReg = tables.attrib_reg;
    info.fetchBufferReg = tables.buffer_reg;
    for (const auto& semantic : tables.semantics) {
        if (semantic.static_vb_index || semantic.static_attribute)
            throw std::runtime_error("unsupported_static_vertex_attribute");
        const auto attrib = read_word(capture, tables.attrib_table + 4u * semantic.semantic);
        const auto slot = attrib & 31u;
        if (slot >= ShaderVertexStageInfo::MaxResources) throw std::runtime_error("vertex_buffer_index");
        const auto descriptor = ps5::gpu::resource_range(tables.buffer_table + 16u * slot, 16, memory);
        auto& fields = info.resources[info.resourcesNum].fields;
        static_assert(sizeof(fields) == 16 && std::endian::native == std::endian::little);
        std::memcpy(fields.data(), descriptor.data(), sizeof(fields));
        const Address base = fields[0] | (Address(fields[1] & 0xffffu) << 32);
        const auto stride = (fields[1] >> 16) & 0x3fffu;
        const auto offset = (attrib >> 14) & 0xfffu;
        const auto format = (attrib >> 5) & 0x1ffu;
        if (format) {
            const auto channels = (format & 3u) + 1u;
            const auto selectors = 4u | ((channels > 1 ? 5u : 0u) << 3u) |
                ((channels > 2 ? 6u : 0u) << 6u) | ((channels > 3 ? 7u : 1u) << 9u);
            fields[3] = (fields[3] & ~0x7ffffu) | ((format >> 2) << 12) | selectors;
        }
        const auto bytes = attribute_size((fields[3] >> 12) & 127u);
        const auto fetch = (attrib >> 26) & 1u;
        // ResolveDraw starts instances at zero. Reject a nonzero
        // compiler-reported offset before publishing either module below.
        const Word first = fetch ? 0u : draw.minimum;
        const auto instances = draw.step.indices.instances;
        const auto records = ps5::gpu::indexed_instance_records(instances, fields[2], fields[3], offset);
        if (fetch && (!records || (instances > records && stride != bytes)))
            throw std::runtime_error("invalid_indexed_instance_extent");
        const Word last = fetch ? records - 1 : draw.maximum;
        const bool zero = !(fields[1] >> 30) &&
            ps5::gpu::indexed_zero_fetch(attrib,base,stride,fields[2],fields[3]);
        if (!base || (fields[1] >> 30) || !stride || (!zero && last >= fields[2]) ||
            offset > stride || bytes > stride - offset)
            throw std::runtime_error("invalid_indexed_vertex_extent");
        if (!zero) ps5::gpu::check_resource_range(base, Address(fields[2]) * stride);
        const auto adjusted = base + offset;
        if (!zero) ps5::gpu::resource_range(adjusted + Address(first) * stride, Address(last - first) * stride + bytes, memory);
        fields[0] = Word(adjusted);
        fields[1] = (fields[1] & 0xffff0000u) | Word(adjusted >> 32);
        auto& dst = info.resourcesDst[info.resourcesNum++];
        dst.registerStart = semantic.hardware_mapping;
        dst.registersNum = semantic.size_in_elements;
        dst.attrId = semantic.semantic;
        dst.fetchIndex = fetch;
    }
    return info;
}

// AnyPS5 7251c7a8 SrtDescriptorEvaluation.cpp tracks flat-slot activity
// internally. Mirror each slot's block membership into a distinct unused
// source bit on a private walk. The original plan owns every borrowed IR
// node. No observer source enters materialization, code generation or a
// guest read. Accept only a walk reproducing all original values and bits.
std::optional<GridActivity> grid_activity(const ResourceCapture& capture,
        const RecompileResult& result, const SrtRuntime& runtime,
        const std::vector<DescriptorValue>& values, const std::vector<Word>& flat,
        const std::vector<uint8_t>& sources) {
    const auto& plan = *capture.plan;
    const auto& snapshot = capture.snapshot;
    const auto n = plan.descriptorSources.size();
    if (snapshot.nullRootReads || !snapshot.srtPoison.empty() || flat != snapshot.flattenedSrt ||
        flat.size() != plan.srtReads.size() || n > UINT32_MAX || flat.size() > UINT32_MAX-n ||
        snapshot.images.size() != plan.info.images.size() ||
        snapshot.samplers.size() != plan.info.samplers.size() ||
        sources.size() != n + snapshot.images.size()) return {};
    GridActivity activity;
    if (!flat.empty()) {
        IrResourcePlan observer;
        observer.stage = plan.stage;
        observer.shaderHash = plan.shaderHash;
        observer.userDataBase = plan.userDataBase;
        observer.userDataCount = plan.userDataCount;
        observer.memoryInfo = plan.memoryInfo;
        observer.descriptorSources = plan.descriptorSources;
        observer.descriptorSources.resize(n + flat.size());
        observer.controlFlow = plan.controlFlow;
        observer.info.images = plan.info.images;
        observer.srtReads = plan.srtReads;
        observer.pureFlatSlots = plan.pureFlatSlots;
        observer.compact = plan.compact;
        observer.srtPlanComplete = plan.srtPlanComplete;
        for (auto& block : observer.controlFlow) {
            for (Word slot : block.flatSlots) {
                if (slot >= flat.size()) return {};
                block.sources.push_back(Word(n+slot));
            }
        }
        std::vector<DescriptorValue> observed;
        std::vector<Word> words;
        std::vector<uint8_t> bits;
        SrtWalker{}.EvaluateRuntimeSources(observer,plan.materializationSources,runtime,
            observed,words,plan.cleanFlatSlots,bits);
        if (observed != values || words != flat || bits.size() != sources.size()+flat.size() ||
            !std::equal(sources.begin(),sources.begin()+n,bits.begin()) ||
            !std::equal(sources.begin()+n,sources.end(),bits.begin()+n+flat.size())) return {};
        for (size_t i=0; i<flat.size(); ++i) {
            if (plan.srtReads[i].flatOffset != i || (!bits[n+i] && flat[i])) return {};
            activity.flat.push_back(bits[n+i]);
        }
    }
    // Match the materialized descriptor in reflected binding order. Equal
    // copies can establish an activity bit only when all agree on it.
    bool flat_binding = false;
    for (const auto& b : result.bindings) {
        if (b.role == DescriptorRole::FlattenedSrt) {
            if (flat_binding || b.guestDescriptor != flat) return {};
            flat_binding = true;
            continue;
        }
        const bool image = b.role == DescriptorRole::GuestImages;
        if (!image && b.role != DescriptorRole::GuestSamplers) continue;
        const auto& records = image ? snapshot.images : snapshot.samplers;
        const size_t width = image ? 8 : 4;
        if (b.guestDescriptor.size() != width*b.count) return {};
        for (size_t index=0; index<b.count; ++index) {
            const auto words = std::span(b.guestDescriptor).subspan(index*width,width);
            std::optional<bool> active;
            for (size_t j=0; j<records.size(); ++j) {
                const auto& record = records[j];
                if (record.dwordCount != width ||
                    !std::equal(words.begin(),words.end(),record.dwords.begin())) continue;
                const auto table = image ? plan.info.images[j].table : plan.info.samplers[j].table;
                const auto source = image ? plan.info.images[j].source : plan.info.samplers[j].source;
                if (table != NoTable || source >= n) return {};
                const bool enabled = sources[source] && (!image || sources[n+j]);
                if (active && *active != enabled) return {};
                active = enabled;
            }
            if (!active || (!*active && std::ranges::any_of(words,[](Word w) { return w != 0; })))
                return {};
            (image ? activity.images : activity.samplers).push_back(*active);
        }
    }
    // A fragment can use SRT reads solely to materialize descriptors.
    // No flattened buffer may escape into the indexed graphics ABI.
    if (plan.stage == IrShaderStage::Pixel) {
        if (flat_binding) return {};
    } else if (flat_binding != !flat.empty()) return {};
    return activity;
}

// A null Sharp is only a reason to request a control-flow proof. It is
// never evidence that the corresponding Metal argument is unused.
bool has_null_descriptor(const RecompileResult& result, bool buffers) {
    for (const auto& b : result.bindings) {
        const size_t width = buffers ? (b.role == DescriptorRole::GuestBuffers ? 4 : 0) :
                             b.role == DescriptorRole::GuestImages ? 8 :
                             b.role == DescriptorRole::GuestSamplers ? 4 : 0;
        if (!width || b.guestDescriptor.size() != width*b.count) continue;
        for (size_t i=0; i<b.count; ++i)
            if (std::ranges::all_of(std::span(b.guestDescriptor).subspan(i*width,width),
                                    [](Word w) { return !w; })) return true;
    }
    return false;
}

std::optional<GridActivity> fragment_activity(const ResourceCapture& resources,
        const RecompileResult& result, const SrtRuntime& runtime) {
    const auto& plan = *resources.plan;
    std::vector<DescriptorValue> values;
    std::vector<Word> flat;
    std::vector<uint8_t> sources;
    SrtWalker{}.EvaluateRuntimeSources(plan,plan.materializationSources,runtime,
        values,flat,plan.cleanFlatSlots,sources);
    auto proof = grid_activity(resources,result,runtime,values,flat,sources);
    if (!proof ||
        (std::ranges::find(proof->images,0u) == proof->images.end() &&
         std::ranges::find(proof->samplers,0u) == proof->samplers.end())) return {};

    // resolve_indexed_stage_resources walks images by ABI slot, even
    // when the compiler reflects the bindings in a different order.
    std::array<std::span<const Word>,4> groups{};
    size_t offset = 0;
    bool sampler = false;
    for (const auto& b : result.bindings) {
        if (b.role == DescriptorRole::GuestSamplers) {
            if (sampler || b.descriptorSet || b.binding != 122 || !b.count) return {};
            sampler = true;
        }
        if (b.role != DescriptorRole::GuestImages) continue;
        const size_t group = b.binding == 68 ? 0 : b.binding == 69 ? 1 : b.binding == 72 ? 2 : b.binding == 75 ? 3 : 4;
        if (b.descriptorSet || !b.count || group >= groups.size() || !groups[group].empty()) return {};
        groups[group] = std::span(proof->images).subspan(offset,b.count);
        offset += b.count;
        // grid_activity has already proved each inactive descriptor is
        // zero and unreachable. Slot 69 requires a typed array argument,
        // even when inactive. Volumes and uint images remain unsupported.
        const bool array = b.binding == 69 && b.imageShape == DescriptorImageShape::Image2DArray;
        if (group && !array && std::ranges::find(groups[group],0u) != groups[group].end()) return {};
    }
    GridActivity ordered;
    for (auto group : groups) ordered.images.insert(ordered.images.end(),group.begin(),group.end());
    ordered.samplers = std::move(proof->samplers);
    return ordered;
}

// ResourceMaterializer places buffer sources first. Require a one-to-one
// match in binding order before attaching any control flow activity bits.
void prove_buffer_activity(const ResourceCapture& resources, const RecompileResult& result,
                           const std::vector<DescriptorValue>& values, const std::vector<uint8_t>& sources,
                           std::vector<Word>& active, std::vector<Word>& original) {
    const auto& plan = *resources.plan;
    for (const auto& b : result.bindings) {
        if (b.role != DescriptorRole::GuestBuffers) continue;
        if (!active.empty() || b.count != plan.info.buffers.size() ||
            b.guestDescriptor.size() != size_t(b.count)*4)
            throw std::runtime_error("unexpected_compute_buffer_plan");
        for (size_t i=0; i<b.count; ++i) {
            const auto& value = values.at(i);
            const auto source = plan.materializationSources.at(i);
            const bool enabled = sources.at(source) != 0;
            const auto words = std::span(b.guestDescriptor).subspan(i*4,4);
            const auto& materialized = resources.snapshot.buffers.at(i);
            const auto& info = plan.info.buffers[i];
            if (value.dwordCount != 4 || materialized.dwordCount != 4 ||
                source != info.source ||
                !std::equal(words.begin(),words.end(),materialized.dwords.begin()) ||
                (enabled && !words[0] && !(words[1] & 0xffffu)) ||
                (!enabled && std::ranges::any_of(words, [](Word w) { return w != 0; })))
                throw std::runtime_error("unverified_compute_buffer_activity");
            // ResourceMaterializer::materializeTables can normalize a
            // scalar-only load. Retain its original V# for live matching.
            const auto raw = std::span(value.dwords).first<4>();
            if (!std::ranges::equal(raw,words) &&
                (!enabled || !info.scalar || info.written || info.atomic || info.formatted ||
                 info.imageAlias != BufferResource::NoImageAlias ||
                 raw[0] != words[0] || (raw[1] & ~0x40000000u) != words[1] ||
                 raw[2] != words[2] || words[3]))
                throw std::runtime_error("unexpected_compute_buffer_normalization");
            original.insert(original.end(),raw.begin(),raw.end());
            active.push_back(enabled);
        }
    }
}

MeshActivity prove_mesh_activity(const ResourceCapture& resources, const RecompileResult& result,
                                 const SrtRuntime& runtime) {
    const auto& plan = *resources.plan;
    std::vector<DescriptorValue> values;
    std::vector<Word> flat, original, buffers;
    std::vector<uint8_t> sources;
    SrtWalker{}.EvaluateRuntimeSources(plan,plan.materializationSources,runtime,
        values,flat,plan.cleanFlatSlots,sources);
    auto proof = grid_activity(resources,result,runtime,values,flat,sources);
    if (!proof) throw std::runtime_error("unverified_mesh_flat_activity");
    prove_buffer_activity(resources,result,values,sources,buffers,original);
    if (buffers.size()!=plan.info.buffers.size())
        throw std::runtime_error("missing_mesh_buffer_activity");
    return {std::move(buffers),std::move(proof->flat)};
}

// AnyPS5 7251c7a8 Dispatch.cpp and ShaderInputState.cpp. Compilation uses
// an immutable snapshot, never permission to execute or publish GPU writes.
int export_grid(const SubmissionCapture& capture, const std::vector<MemoryRegion>& memory,
                const std::string& hash, const std::filesystem::path& dir, Address segment,
                const ps5::gpu::GridStep& grid, size_t ordinal) {
    auto read = [&](Word reg) {
        const auto value = ps5::gpu::register_value(grid.registers, 0x2c00 + reg);
        if (!value) throw std::runtime_error("missing_dispatch_register");
        return *value;
    };
    if (grid.control != 0x41) throw std::runtime_error("unsupported_grid_control");
    const auto bound = ps5::gpu::bind_indexed_program(capture.resources,
        ps5::gpu::IndexedProgramStage::compute, read(0x20c), read(0x20d), grid.offset);
    const auto& header = find_resource(capture,bound.header_address);
    const auto rsrc = read(0x213);
    if (rsrc & 1) throw std::runtime_error("unsupported_compute_scratch");
    std::vector<Word> users((rsrc >> 1) & 31);
    for (Word i = 0; i < users.size(); ++i) users[i] = read(0x240 + i);
    std::array<Word,3> local{};
    const auto target = Target();
    size_t threads = 1;
    for (Word i = 0; i < 3; ++i) {
        local[i] = read(0x207 + i) & 0xffff;
        if (!local[i] || local[i] > target.maxWorkgroupSize[i] || local[i] > target.maxWorkgroupInvocations / threads)
            throw std::runtime_error("invalid_compute_group");
        threads *= local[i];
    }
    const auto shared = ps5::gpu::register_value(grid.registers,0x2e28).value_or(0) & 15;
    const auto lds = std::min(((rsrc >> 15) & 511u) * 128u, 16384u);
    if (lds * 4 > target.maxWorkgroupSharedMemoryBytes)
        throw std::runtime_error("unsupported_compute_lds");
    const ShaderComputeStageInfo info{local,lds,{bool(rsrc&128),bool(rsrc&256),bool(rsrc&512)},
        bool(rsrc&1024),((rsrc>>11)&3u)+1u,{},0,shared ? read(0x212)&63u : 0u,shared};
    const GuestContext context{64u,0,users,info,std::nullopt,std::nullopt,memory,
                               primitive_float_mode(header,0x212),{},{}};
    const auto bytes = bound.instructions();
    if (bytes.empty() || bytes.size()%4) throw std::runtime_error("invalid_grid_program");
    std::vector<Word> code(bytes.size()/4);
    std::memcpy(code.data(),bytes.data(),bytes.size());
    const ShaderBinary shader{ShaderStage::Compute,bound.entry,code,bound.header_address,
                              std::as_bytes(bound.header)};
    RequestMemoryView bounded(memory);
    const auto runtime = bounded.MakeRuntime(users,bound.entry);
    if (!runtime.readMemory || !runtime.accessible) throw std::runtime_error("bounded_runtime_callbacks_missing");
    std::vector<Word> active, original;
    std::optional<GridActivity> activity;
    const auto compiled = [&] {
        try {
            const RecompileRequest request{shader,context,target,{0,0,0,128},std::nullopt,false};
            const auto resources = CaptureResources(request,runtime);
            const auto result = Recompile(request,*resources);
            // The pinned resource walker skips sources on proven inactive
            // branches. Recover its activity bits over the same immutable
            // inputs. Never classify a null descriptor from its bytes alone.
            const auto& plan = *resources->plan;
            std::vector<DescriptorValue> values;
            std::vector<Word> flat;
            std::vector<uint8_t> sources;
            SrtWalker{}.EvaluateRuntimeSources(plan,plan.materializationSources,runtime,
                values,flat,plan.cleanFlatSlots,sources);
            activity = grid_activity(*resources,*result,runtime,values,flat,sources);
            prove_buffer_activity(*resources,*result,values,sources,active,original);
            return result;
        } catch (const std::exception& e) {
            // Upstream diagnostics may append the full serialized request.
            const std::string_view what(e.what());
            throw std::runtime_error(what.find("descriptor source") != std::string_view::npos
                ? "unresolved_compute_descriptor" : "compute_compile_failed");
        }
    }();
    const auto& result = *compiled;
    if (result.poisonedSrtReads || result.imageTableFaults)
        throw std::runtime_error("compiler_reported_unresolved_descriptor_reads");
    write_module(nullptr,result);
    if (!std::filesystem::create_directory(dir)) throw std::runtime_error("cannot_create_grid_directory");
    write_module((dir/"compute.spv").c_str(),result);
    write_metadata((dir/"compute.json").c_str(),result,
                   GridSelection{grid,segment,ordinal,local,std::move(active),std::move(original),std::move(activity)},
                   capture,hash,shader);
    std::printf("mode=indexed_stream_grid ordinal=%zu compile_success=1\n",ordinal);
    return 0;
}

int run_indexed_pair(const char* path, std::string_view selection, const char* pair_dir,
                     const char* ranges_path = nullptr, bool compute = false,
                     const char* batch_grids = nullptr) {
    auto parse = [](std::string_view text) {
        std::size_t value{};
        const auto end = text.data() + text.size();
        const auto parsed = std::from_chars(text.data(),end,value);
        if (parsed.ec != std::errc{} || parsed.ptr != end)
            throw std::runtime_error("invalid_indexed_draw_ordinal");
        return value;
    };
    const auto requested = parse(selection);
    const auto grids = batch_grids ? parse(batch_grids) : 0;
    if (batch_grids && (!ranges_path || compute || (!requested && !grids) ||
                        requested > 4096 || grids > 4096))
        throw std::runtime_error("invalid_indexed_batch_count");
    const std::filesystem::path output(pair_dir);
    if (std::filesystem::exists(output)) throw std::runtime_error("pair_output_directory_exists");
    const auto bytes = read_file(path);
    auto capture = ps5::gpu::decode_submission(bytes);
    ps5::gpu::validate_submission(capture);
    std::string hash;
    if (ranges_path) {
        const auto ranges = read_file(ranges_path, ps5::gpu::indexed_ranges_limit);
        const auto initial = capture.resources.size();
        if (!ps5::gpu::append_indexed_ranges(capture, ranges).empty())
            throw std::runtime_error("incomplete_indexed_ranges");
        if (capture.resources.size() == initial)
            throw std::runtime_error("empty_indexed_ranges_use_indexed_pair");
        const auto identity = ps5::gpu::indexed_identity(bytes, ranges);
        hash = sha256(std::as_bytes(std::span(identity)));
    } else {
        hash = sha256(std::as_bytes(std::span(bytes)));
    }
    // Ranges can reallocate capture.resources. Borrow storage only after extension.
    std::vector<ps5::gpu::Snapshot> snapshots;
    std::vector<MemoryRegion> memory;
    for (const auto& r : capture.resources) {
        snapshots.push_back({r.address, r.bytes});
        memory.push_back({r.address, std::as_bytes(std::span(r.bytes))});
    }
    const ps5::gpu::Submission input{capture.commands.words, snapshots};
    const auto address = capture.commands.address;
    ps5::gpu::IndexedSegments plan;
    if (ranges_path) {
        plan = ps5::gpu::plan_indexed_segments(input, address, ps5::gpu::IndexedTailPolicy::uma,
                                               ps5::gpu::indexed_context_policy());
        if (plan.skipped_context_pairs && (plan.segments.size() != 1 || (plan.flip && !plan.existing_display)))
            throw std::runtime_error("unsupported_indexed_context_recovery");
    } else {
        auto queue = ps5::gpu::CommandReducer{}.reduce_indexed(input, address);
        plan.segments.push_back({address, 0, std::move(queue), input.words.size(), input.words.size()});
    }
    // All borrowed ranges and register states stay alive throughout this
    // synchronous export. Linked programs and their SGPR spans are draw-local.
    auto export_draw = [&](const auto& segment, const ps5::gpu::IndexedDrawStep* draw,
                           size_t ordinal, const std::filesystem::path& dir) {
        const auto& packet = draw->indices;
        auto reg = [&](Word key) { return ps5::gpu::register_value(draw->registers, key); };
        const auto base = reg(0xc24a);
        const bool strip = packet.automatic && reg(0xc242) == 6u;
        if (!base || *base > INT32_MAX || reg(0xc24b).value_or(0u) ||
            (strip ? packet.count < 3 : (reg(0xc242) != 4u || packet.count % 3)))
            throw std::runtime_error("unsupported_indexed_draw_state");
        Word minimum = *base, maximum = *base + packet.count - 1;
        if (!packet.automatic) {
            const auto raw = ps5::gpu::resource_range(packet.address, packet.bytes, snapshots);
            const auto indices = ps5::gpu::effective_indices(raw, packet.width, *base);
            const auto bounds = std::minmax_element(indices.begin(), indices.end());
            minimum = *bounds.first;
            maximum = *bounds.second;
        }
        const IndexedSelection selected{*draw, *base, minimum, maximum,
                                        ranges_path ? std::optional{segment.address} : std::nullopt, ordinal};
        // State.cpp routes GS_EN through a mesh program even when the
        // primitive header has type 2. Never emit a plain vertex pair for it.
        std::optional<MeshConfiguration> mesh;
        if (ps5::gpu::indexed_mesh_route(*draw)) {
            if (!packet.automatic && !ranges_path)
                throw std::runtime_error("indexed_mesh_requires_stream");
            const auto m = ps5::gpu::indexed_mesh_plan(*draw);
            mesh = MeshConfiguration{m.inputPrimitive, m.primitivesPerGroup, m.verticesPerGroup,
                m.maxVertices, m.maxPrimitives, m.threadsPerGroup, m.ldsSizeDwords,
                m.provokingVertex, m.esgsItemSize, m.outputPrimitiveSize, m.verticesPerPrimitive};
        } else validate_vertex_route(selected);
        const auto vs = indexed_program(capture, *draw, ps5::gpu::IndexedProgramStage::primitive);
        const auto ps = indexed_program(capture, *draw, ps5::gpu::IndexedProgramStage::pixel);
        const auto vs_users = mesh ? ps5::gpu::merged_mesh_users(*draw) : ps5::gpu::graphics_users(*draw, true);
        if (mesh && !packet.automatic) {
            // AnyPS5 7251c7a8 Driver/Draw/Draw.cpp setMeshIndexBuffer
            // supplies the same selected interval as GraphicsDrawParameters.
            // The raw descriptor reads whole dwords, unlike the min/max
            // proof above. Its entire rounded view must also be captured.
            static_assert(MeshIndexBufferUserWord == 4);
            const auto descriptor = ps5::gpu::indexed_mesh_index_descriptor(packet);
            ps5::gpu::resource_range(packet.address, descriptor[2], snapshots);
        }
        const auto ps_users = ps5::gpu::graphics_users(*draw, false);
        const PairPrograms pair(vs, ps, vs_users.words, ps_users.words,
                                mesh ? ShaderStage::Mesh : ShaderStage::Vertex);
        const auto vertex = indexed_vertex(capture, pair, selected, snapshots);
        auto pixel = decode_pixel_context(selected, header_input_count(*ps.header_resource));
        if (mesh) pixel.layerExported = ps5::gpu::indexed_mesh_pixel_layer(*draw, pixel.ancillary);
        pixel.targetExportMapping = export_mappings(selected, true);

        const GraphicsDrawParameters params{packet.address, packet.count, packet.width, packet.instances};
        const GraphicsCompileContext vg{vs_users.first_sgpr, pair.linked, mesh, std::nullopt, params, std::nullopt, false};
        const GraphicsCompileContext pg{ps_users.first_sgpr, pair.linked, mesh, std::nullopt, params, std::nullopt, false};
        const GuestContext vc{(require_context(selected, 0x2d5u) & 0x00400000u) ? 32u : 64u,
            vs_users.first_sgpr, pair.vertex_users, std::nullopt, std::nullopt, vertex, memory,
            primitive_float_mode(*vs.header_resource, 0x08au), {}, {}};
        const GuestContext pc{pixel.wave32 ? 32u : 64u, ps_users.first_sgpr, pair.fragment_users,
            std::nullopt, pixel, std::nullopt, memory, fragment_float_mode(*ps.header_resource), {}, {}};
        RequestMemoryView bounded(memory);
        std::optional<GridActivity> sampling;
        std::optional<MeshActivity> mesh_activity;
        std::vector<Word> vertex_buffers, pixel_buffers;
        const auto compile = [&](const RecompileRequest& request, std::vector<Word>& buffer_activity) {
            const auto runtime = bounded.MakeRuntime(request.context.userData, request.shader.codeAddress);
            if (!runtime.readMemory || !runtime.accessible) throw std::runtime_error("bounded_runtime_callbacks_missing");
            try {
                if (request.shader.stage == ShaderStage::Mesh && !packet.automatic) {
                    const auto resources = CaptureResources(request,runtime);
                    const auto captured = Recompile(request,*resources);
                    if (captured->poisonedSrtReads || captured->imageTableFaults)
                        throw std::runtime_error("compiler_reported_unresolved_descriptor_reads");
                    mesh_activity = prove_mesh_activity(*resources,*captured,runtime);
                    return *captured;
                }
                auto result = Recompile(request);
                if (result.poisonedSrtReads || result.imageTableFaults)
                    throw std::runtime_error("compiler_reported_unresolved_descriptor_reads");
                const bool pixel_stage = request.shader.stage == ShaderStage::Fragment;
                const bool prove_sampling = pixel_stage && has_null_descriptor(result,false);
                const bool prove_buffers = (pixel_stage || request.shader.stage == ShaderStage::Vertex) &&
                                           has_null_descriptor(result,true);
                if (prove_sampling || prove_buffers) {
                    const auto resources = CaptureResources(request,runtime);
                    const auto captured = Recompile(request,*resources);
                    if (captured->poisonedSrtReads || captured->imageTableFaults)
                        throw std::runtime_error("compiler_reported_unresolved_descriptor_reads");
                    if (prove_sampling) sampling = fragment_activity(*resources,*captured,runtime);
                    if (prove_buffers) {
                        const auto& plan = *resources->plan;
                        std::vector<DescriptorValue> values;
                        std::vector<Word> flat, original;
                        std::vector<uint8_t> sources;
                        SrtWalker{}.EvaluateRuntimeSources(plan,plan.materializationSources,runtime,
                            values,flat,plan.cleanFlatSlots,sources);
                        prove_buffer_activity(*resources,*captured,values,sources,buffer_activity,original);
                        if (buffer_activity.size() != plan.info.buffers.size() ||
                            std::ranges::find(buffer_activity,0u) == buffer_activity.end())
                            throw std::runtime_error("missing_graphics_buffer_activity");
                    }
                    if (prove_buffers || (prove_sampling && sampling)) return *captured;
                }
                return result;
            } catch (const std::exception& error) {
                std::string_view text(error.what());
                const char* stage = request.shader.stage == ShaderStage::Mesh ? "mesh" :
                                    request.shader.stage == ShaderStage::Vertex ? "vertex" : "fragment";
                throw std::runtime_error(std::string(stage) + "_compile_failed: " +
                    std::string(text.substr(0, std::min<std::size_t>(text.find("RecompileRequest:"), 512))));
            }
        };
        const auto vertex_result = compile({pair.linked[0].binary, vc, Target(bool(mesh)), {0u, 0u, 0u, mesh ? MeshDrawPushOffsetBytes : 124u}, vg, false},vertex_buffers);
        if (!packet.automatic && !vertex.resourcesNum &&
            (!vertex_result.vertexAttributes.empty() || !vertex_result.vertexInputs.empty()))
            throw std::runtime_error(mesh ? "unsupported_indexed_mesh_vertex_inputs" :
                                            "unexpected_indexed_vertex_inputs");
        if (packet.automatic && vertex_result.vertexAttributes.size() != vertex.resourcesNum)
            throw std::runtime_error("automatic_vertex_attribute_mismatch");
        // AnyPS5 Driver::FoldDrawOffsets can change the selected records
        // after recompilation. Only publish if the proved ranges still apply.
        for (const auto sgpr : {vertex_result.vertexOffsetSgpr, vertex_result.instanceOffsetSgpr}) {
            if (sgpr < 0) continue;
            const auto slot = Word(sgpr) - vs_users.first_sgpr;
            if (slot >= vs_users.words.size() || vs_users.words[slot])
                throw std::runtime_error("unsupported_indexed_shader_offset");
        }
        const auto pixel_result = compile({pair.linked[1].binary, pc, Target(bool(mesh), !packet.automatic), {0u, 0u, 0u, mesh ? MeshDrawPushOffsetBytes : 128u}, pg, false},pixel_buffers);
        write_module(nullptr, vertex_result);
        write_module(nullptr, pixel_result);
        if (!std::filesystem::create_directory(dir)) throw std::runtime_error("cannot_create_pair_output_directory");
        write_module((dir / (mesh ? "mesh.spv" : "vertex.spv")).c_str(), vertex_result);
        write_metadata((dir / (mesh ? "mesh.json" : "vertex.json")).c_str(), vertex_result, selected, capture, hash, pair.linked[0].binary,
                       nullptr, mesh_activity ? &*mesh_activity : nullptr,vertex_buffers);
        write_module((dir / "fragment.spv").c_str(), pixel_result);
        write_metadata((dir / "fragment.json").c_str(), pixel_result, selected, capture, hash,
                       pair.linked[1].binary, sampling ? &*sampling : nullptr,nullptr,pixel_buffers);
        std::printf("mode=%s ordinal=%zu packet_word_offset=%zu index_count=%u index_width=%u compile_success=1\n",
                    ranges_path ? "indexed_stream_pair" : "indexed_pair",
                    ordinal, packet.draw_offset, packet.count, packet.width);
    };
    // Ordinals span the chain, but packet offsets stay local to each segment.
    if (batch_grids) {
        size_t dispatches = 0;
        for (const auto& segment : plan.segments)
            for (const auto& event : segment.queue.steps)
                dispatches += std::holds_alternative<ps5::gpu::GridStep>(event);
        if (requested > plan.draws) throw std::runtime_error("indexed_draw_ordinal_out_of_range");
        if (grids > dispatches) throw std::runtime_error("grid_ordinal_out_of_range");
        if (!std::filesystem::create_directory(output))
            throw std::runtime_error("cannot_create_batch_output_directory");
    }
    size_t draws_seen = 0, grids_seen = 0;
    for (const auto& segment : plan.segments) for (const auto& event : segment.queue.steps) {
        if (const auto* grid = std::get_if<ps5::gpu::GridStep>(&event)) {
            const auto i = grids_seen++;
            if (batch_grids && i < grids)
                export_grid(capture,memory,hash,output/("grid"+std::to_string(i)),segment.address,*grid,i);
            else if (!batch_grids && compute && i == requested)
                return export_grid(capture,memory,hash,output,segment.address,*grid,i);
        } else if (const auto* draw = std::get_if<ps5::gpu::IndexedDrawStep>(&event)) {
            const auto i = draws_seen++;
            if (batch_grids && i < requested)
                export_draw(segment,draw,i,output/("pair"+std::to_string(i)));
            else if (!batch_grids && !compute && i == requested) {
                export_draw(segment,draw,i,output);
                return 0;
            }
        }
    }
    if (batch_grids && draws_seen >= requested && grids_seen >= grids) return 0;
    throw std::runtime_error(compute || grids_seen < grids ? "grid_ordinal_out_of_range" :
                                                        "indexed_draw_ordinal_out_of_range");
}
}
