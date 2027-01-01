#include "scoped_mixed_retained.hpp"
using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::runtime_error("retained assertion " + std::to_string(line));
}

void reject(std::string_view reason, auto action) {
    try { action(); }
    catch (const gpu::Error& e) { if (reason == e.reason) return; throw; }
    catch (const std::runtime_error& e) { if (reason == e.what()) return; throw; }
    throw std::runtime_error("accepted invalid retained pass");
}
}
#include "scoped_indexed_import_test.hpp"

void check_mixed_retained(const MixedIndexedRun& run,
        const std::function<void(IndexedCompilerTools)>& execute) {
    @autoreleasepool {
        const auto& passes = run.bindings.prefix.at(0).passes;
        const auto target = resolve_indexed_attachment(passes.at(0),true);
        check(passes.size()==2 && target.width==128 && target.height==128);
        // Exercise the global ordinal split without creating hundreds of
        // shader artifacts or treating window-local pins as global receipts.
        MixedIndexedBindings large;
        auto& plan = large.plan;
        plan.handle = 1;
        plan.pre_wait_count = 482;
        plan.render_wait = 6000;
        for (size_t i=0; i<482; ++i) {
            if (i%256==0) large.prefix.push_back({i,{}});
            auto& pass = large.prefix.back().passes.emplace_back(passes.front());
            pass.draw = 10+10*i;
            pass.index.instances = 2u<<(i%7);
            plan.draws.push_back(pass.draw);
        }
        plan.draws.push_back(6010);
        auto inspect = [&] {
            return retained_detail::preflight(large,std::span(plan.draws).first(482),run.inherited,target,{});
        };
        check(inspect().size()==482);
        auto& batch = large.prefix.back();
        batch.first_ordinal = 0;
        reject("invalid_retained_batch",inspect);
        batch.first_ordinal = 256;
        auto& last = batch.passes.back();
        last.cx[0x318]+=256;
        reject("indexed_attachment_change",inspect);
        last.cx[0x318]-=256;
        last.cx[0x205] = 0;
        reject("unsupported_indexed_raster",inspect);
        last.cx[0x205] = 0x240;
        plan.effects.push_back({SyncStep::event,plan.draws[256]-1,1});
        reject("interrupted_retained_pass",inspect);
        plan.effects.clear();
        plan.dispatches.push_back(plan.draws[255]+1);
        reject("interrupted_retained_pass",inspect);
        plan.dispatches.clear();
        last.index.instances = gpu::generic_vertex_budget/3;
        reject("invalid_retained_draw",inspect);

        const auto queue = [MTLCreateSystemDefaultDevice() newCommandQueue];
        check(queue.device.hasUnifiedMemory);
        std::vector<uint8_t> initial(target.color.bytes,0x5a);
        const auto window = run.project(0,0);
        check(window.capture == run.project(0,1).capture);
        GeneratedPairs generated;
        generated.write(window.capture,passes,{},false);
        const auto state = retained_detail::preflight(run.bindings,run.offsets,run.inherited,target,{});
        const auto id0 = retained_detail::request(window,0,passes.front(),state.front(),run.inventory);
        for (const char* failure : {"projection","inventory","ordinal","offset"}) {
            IndexedCompilerTools tools{INDEXED_TEST_PYTHON,INDEXED_TEST_EXPORTER,generated.root,
                                       std::filesystem::path("/")/failure,"/translate"};
            reject("indexed_window_receipt_mismatch",[&] { retained_detail::compiler(run,tools)(window,id0); });
        }
        {
            IndexedCompilerTools tools{INDEXED_TEST_PYTHON,INDEXED_TEST_EXPORTER,generated.root,
                                       "/validator","/translate"};
            reject("invalid_indexed_window",[&] { IndexedWindowBatch bad(tools,0,257,{}); });
            reject("invalid_indexed_window",[&] { IndexedWindowBatch bad(tools,4095,2,{}); });
            const auto wire=indexed_context_wire(0,window.pass,retained_detail::inventory_digest(run.inventory));
            std::stop_source cancel;
            IndexedWindowBatch batch(tools,0,2,cancel.get_token());
            batch.compile(window.capture,id0,wire);
            cancel.request_stop();
            const auto next=run.project(0,1);
            const auto id1=retained_detail::request(next,1,passes.back(),state.back(),run.inventory);
            reject("cancelled",[&] { batch.compile(next.capture,id1,wire); });
            reject("invalid_indexed_window",[&] { batch.compile(next.capture,id1,wire); });
        }
        for (std::string_view mode : {"cancel","history","ordinal","index","register","segment",
                                      "stale","pending","pin","stage","late_cancel","success"}) {
            std::stop_source source;
            auto attempt = run;
            attempt.stop = source.get_token();
            if (mode=="cancel") source.request_stop();
            attempt.project = [&](size_t first, size_t local) {
                auto w = run.project(first,local);
                if (local) {
                    if (mode=="ordinal") w.ordinal = 0;
                    if (mode=="index") ++w.pass.index.instances;
                    if (mode=="register") ++w.pass.sh.at(12);
                    if (mode=="segment") w.capture.commands.address += 4;
                    if (mode=="pending") w.fragment_layout.direct_images.set(0);
                    if (mode=="stale") w.capture.resources.back().bytes.back() ^= 1;
                }
                return w;
            };
            size_t imported = 0;
            auto compile = retained_detail::compiler(attempt,{INDEXED_TEST_PYTHON,INDEXED_TEST_EXPORTER,
                                                              generated.root,"/validator","/translate"});
            auto verify = [&](const IndexedCompilerWindow& w, const gpu::IndexedPairRequest& request) {
                check(request.ordinal==imported && request.offset==run.offsets[imported]);
                ++imported;
                if (mode=="success") return compile(w,request);
                auto pin = generated.pins.at(request.ordinal);
                if (mode=="pin" && request.ordinal) pin[0] ^= 1;
                auto pair = gpu::import_indexed_pair(w.capture,request,generated.root,pin);
                if (mode=="stage" && request.ordinal) pair.draw.fragment.stage = gpu::CompiledStage::vertex;
                if (mode=="late_cancel" && request.ordinal) source.request_stop();
                return pair;
            };
            auto render = [&] { return replay_mixed_retained(queue,attempt,target,initial,verify); };
            if (mode=="history") {
                reject("missing_indexed_raster_register",[&] {
                    retained_detail::preflight(run.bindings,run.offsets,{},target,{});
                });
            } else if (mode=="success") {
                const auto pixels = render();
                check(imported==2 && pixels.size()==initial.size());
                for (size_t i=0; i<pixels.size(); i+=4)
                    check(!pixels[i] && pixels[i+1]==255 && !pixels[i+2] && pixels[i+3]==255);
            } else {
                reject(mode=="cancel" || mode=="late_cancel" ? "cancelled" :
                       mode=="pending" ? "unverified_retained_descriptor" :
                       mode=="pin" ? "indexed_pair_manifest_mismatch" :
                       mode=="stale" ? "changed_indexed_binding" :
                       mode=="stage" ? "mismatched_retained_pair" : "mismatched_retained_window",render);
                if (mode=="cancel") check(!imported);
            }
            check(std::ranges::all_of(initial,[](auto byte) { return byte==0x5a; }));
        }
        check(!live_mixed_renderer({}));
        IndexedCompilerTools tools{INDEXED_TEST_PYTHON,INDEXED_TEST_EXPORTER,generated.root,
                                   "/validator","/translate"};
        std::vector<uint8_t> staged(target.color.bytes);
        run.journal.read_ordered_image(target.color.address,staged);
        check(staged[2]==255 && staged[1]==0);
        check(live_mixed_renderer(tools)(run)==2);
        run.journal.read_ordered_image(target.color.address,staged);
        for (size_t i=0;i<staged.size();i+=4)
            check(!staged[i] && staged[i+1]==255 && !staged[i+2] && staged[i+3]==255);
        reject("invalid_mixed_dense_producer",[&] { live_mixed_renderer(tools)(run); });
        execute(tools);
    }
}

static void check_bc7_array(id<MTLDevice> device) {
    using W=uint32_t;
    constexpr W base=0x28000000, width=267, height=259;
    IndexedArrayUse use{17,8,{base>>8,(181u<<20)|(((width-1)&3)<<30),((height-1)<<14)|((width-1)/4),
                              0xd0900fac,1,0x700000,0,0}};
    auto read=[](uint64_t address,std::span<uint8_t> dst) {
        check(address>=base && address<base+8*65536 && !(address%65536) && dst.size()==65536);
        for (W i=0;i<65536;i+=4) {
            const W word=address-base+i;
            std::memcpy(dst.data()+i,&word,4);
        }
        return true;
    };
    IndexedArrayInputs inputs;
    inputs.pin(use,{},[](auto a,auto n){check(a==base && n==8*65536);},read);
    if (!device.supportsBCTextureCompression) {
        reject("unsupported_indexed_array_texture",[&]{indexed_array_texture(device,use,[](auto){});});
        return;
    }
    auto texture=indexed_array_texture(device,use,[&](auto upload){inputs.stream(use,read,upload);});
    check(texture.pixelFormat==MTLPixelFormatBC7_RGBAUnorm && texture.textureType==MTLTextureType2DArray &&
          texture.width==width && texture.height==height && texture.arrayLength==2);
    // Independent byte contributions of each Standard64KB block coordinate.
    constexpr W xb[]={64,128,512,2048,8192,32768}, yb[]={16,32,256,1024,4096,16384};
    constexpr W columns=(width+3)/4, rows=(height+3)/4;
    std::vector<W> blocks(columns*rows*4);
    for (W layer=0;layer<2;++layer) {
        [texture getBytes:blocks.data() bytesPerRow:columns*16 bytesPerImage:columns*rows*16
                 fromRegion:MTLRegionMake2D(0,0,width,height) mipmapLevel:0 slice:layer];
        for (W y=0;y<rows;++y) for (W x=0;x<columns;++x) {
            W offset=(layer*4+2*(y/64)+x/64)*65536;
            for (W i=0;i<6;++i) {
                if (x&(1u<<i)) offset+=xb[i];
                if (y&(1u<<i)) offset+=yb[i];
            }
            for (W i=0;i<4;++i) check(blocks[4*(y*columns+x)+i]==offset+4*i);
        }
    }
    inputs.verify(read);
    reject("stale_indexed_array",[&]{
        inputs.verify([&](uint64_t address,std::span<uint8_t> bytes) {
            const bool ok=read(address,bytes);
            if (address==base+7*65536) bytes.back()^=1; // even unused edge padding is pinned
            return ok;
        });
    });
    reject("invalid_indexed_array_tile",[&]{
        indexed_array_texture(device,use,[](auto upload){upload(0,0,0,256,256,{});});
    });
}

void check_array_texture() {
    @autoreleasepool {
        using W=uint32_t;
        // More than 128 MiB of mapped Standard data, with partial edges
        // along both axes. Generate a different pattern for every tile.
        constexpr W width=389, height=395, layers=137, base=0x20000000;
        IndexedArrayUse use{23,4,{base>>8,50u<<20,((height-1)<<14)|((width-1)/4),
                                  0xd0900fac,layers-1,0x700000,0,0}};
        auto device=MTLCreateSystemDefaultDevice();
        check(device.hasUnifiedMemory);
        check_bc7_array(device);
        IndexedArrayInputs inputs;
        auto read=[](uint64_t a,std::span<uint8_t> dst) {
            check(a>=base && !(a%65536) && dst.size()==65536);
            const W block=(a-base)/65536;
            for (W i=0; i<16384; ++i) {
                const W pixel=(block<<16)|i;
                std::memcpy(dst.data()+4*i,&pixel,4);
            }
            return true;
        };
        inputs.pin(use,{},[](auto a,auto n){check(a==base && n==layers*1024*1024);},read);
        auto texture=indexed_array_texture(device,use,[&](auto upload){inputs.stream(use,read,upload);});
        check(texture.storageMode==MTLStorageModeShared && texture.textureType==MTLTextureType2DArray &&
              texture.arrayLength==layers && texture.pixelFormat==MTLPixelFormatRGB10A2Unorm);
        std::vector<W> pixels(width*height);
        for (W layer=0;layer<layers;++layer) {
            [texture getBytes:pixels.data() bytesPerRow:4*width bytesPerImage:4*width*height
                    fromRegion:MTLRegionMake2D(0,0,width,height) mipmapLevel:0 slice:layer];
            for (W y=0;y<height;++y) for (W x=0;x<width;++x) {
                const W block=16*layer+4*(y/128)+x/128;
                auto spread=[](W value) {
                    value=(value|(value<<4))&0x0f0f;
                    value=(value|(value<<2))&0x3333;
                    return (value|(value<<1))&0x5555;
                };
                const W index=(x&3)|((y&3)<<2)|(spread((y&127)>>2)<<4)|(spread((x&127)>>2)<<5);
                check(pixels[y*width+x]==((block<<16)|index));
            }
        }
        inputs.verify(read);
        use.descriptor[2]=0;
        use.descriptor[4]=0;
        reject("incomplete_indexed_array",[&]{indexed_array_texture(device,use,[](auto){});});
        reject("invalid_indexed_array_tile",[&]{
            indexed_array_texture(device,use,[](auto upload){upload(1,0,0,1,1,{});});
        });
    }
}
