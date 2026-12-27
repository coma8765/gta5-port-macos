#include "indexed_depth_uma.inc"

// Additional attachments for a shared indexed pass. Slot zero uses the
// ordinary indexed surface so statistics and format handling stay common.
struct GeometryAttachments {
    IndexedGeometryPass plan;
    std::vector<IndexedSurface> extra;
    std::vector<id<MTLTexture>> textures;
    IndexedDepthUma depth;

    template<class Overlap>
    bool active(Overlap overlaps) const {
        for (const auto& t : plan.colors.targets) {
            const auto keys = plan.key_plane(t);
            if (overlaps(t.color.address,t.color.bytes) || overlaps(keys.address,keys.bytes)) return true;
        }
        for (auto r : {plan.depth.depth,plan.depth.stencil,plan.depth.htile})
            if (overlaps(r.address,r.bytes)) return true;
        return false;
    }

    // Attachment equality uses active DCC keys. IndexedSurface retains the
    // acquired suffix separately and indexed_writeback restores it verbatim.
    IndexedSurface color_target(const IndexedDrawStep& draw, std::span<const Snapshot> current,
                                Word slot) const {
        const auto& target = plan.colors.targets.at(slot);
        const auto keys = plan.key_plane(target);
        auto surface = indexed_target(draw,current,slot);
        if (surface.address != target.color.address || surface.bytes != target.color.bytes ||
            surface.key_address != keys.address || surface.key_bytes != keys.bytes)
            fail("indexed_attachment_change");
        return surface;
    }

    id<MTLRenderCommandEncoder> begin(id<MTLDevice> device, id<MTLCommandBuffer> commands,
            id<MTLTexture> primary, const IndexedDrawStep& draw, std::span<const Snapshot> current,
            IndexedPresentation* display) {
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        const auto& d = plan.depth;
        const bool post = plan.colors.targets.empty() && indexed_post_depth_route(draw);
        if (d.element != 4 && !post) fail("unsupported_indexed_geometry_depth");
        auto decoded = indexed_depth_decode(d,indexed_geometry_depth(plan,current));
        depth.prepare(device,pass,d.width,d.height,decoded.depth,decoded.stencil,commands,d.element==2);
        if (post) {
            if (!primary || primary.width != d.width || primary.height != d.height)
                fail("indexed_geometry_dimensions");
            textures.push_back(primary);
            auto target = pass.colorAttachments[0];
            target.texture = primary;
            target.loadAction = MTLLoadActionLoad;
            target.storeAction = MTLStoreActionStore;
        }
        for (Word slot=0; slot<plan.colors.targets.size(); ++slot) {
            if (display && display->selects(plan.colors.targets[slot].color.address))
                fail("invalid_geometry_display");
            if (slot) extra.push_back(color_target(draw,current,slot));
            auto texture = slot ? indexed_texture_uma(device,extra.back()) : primary;
            if (!texture) fail("indexed_geometry_allocation");
            textures.push_back(texture);
            auto attachment = pass.colorAttachments[slot];
            attachment.texture = texture;
            attachment.loadAction = MTLLoadActionLoad;
            attachment.storeAction = MTLStoreActionStore;
        }
        auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
        if (!encoder) fail("indexed_geometry_encoder");
        return encoder;
    }

    // A query-only pass has no color attachments. Load the same captured
    // D32(/S8) image as the geometry path, including nonuniform depth.
    id<MTLRenderCommandEncoder> begin_query(id<MTLDevice> device, id<MTLCommandBuffer> commands,
            id<MTLBuffer> counts, const IndexedDrawStep& draw, std::span<const Snapshot> current) {
        const auto& d = plan.depth;
        if (d.element != 4 || !d.tests.depth || d.write_depth || d.write_stencil ||
            !plan.colors.targets.empty() || !counts)
            fail("invalid_indexed_query_depth");
        const auto decoded = indexed_depth_decode(d,indexed_query_depth(draw,current));
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        depth.prepare(device,pass,d.width,d.height,decoded.depth,decoded.stencil,commands);
        pass.depthAttachment.storeAction = MTLStoreActionDontCare;
        if (d.stencil.bytes) pass.stencilAttachment.storeAction = MTLStoreActionDontCare;
        pass.visibilityResultBuffer = counts;
        auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
        if (!encoder) fail("indexed_query_encoder");
        return encoder;
    }

    void bind(id<MTLDevice> device, id<MTLRenderCommandEncoder> encoder,
              MTLRenderPipelineDescriptor* pipeline, const IndexedDrawStep& draw) {
        const auto d = indexed_depth_layout(draw);
        auto state = [MTLDepthStencilDescriptor new];
        if (d.stencil.bytes) pipeline.stencilAttachmentPixelFormat = depth.texture.pixelFormat;
        if (d.tests.stencil) {
            auto face = [](IndexedStencilFace f) {
                auto op = [&](Word code) {
                    switch (code) {
                    case 0: return MTLStencilOperationKeep;
                    case 1: return MTLStencilOperationZero;
                    case 3: return MTLStencilOperationReplace;
                    case 5: return MTLStencilOperationIncrementClamp;
                    case 6: return MTLStencilOperationDecrementClamp;
                    case 7: return MTLStencilOperationInvert;
                    case 8: return MTLStencilOperationIncrementWrap;
                    case 9: return MTLStencilOperationDecrementWrap;
                    default: fail("unsupported_indexed_geometry_stencil");
                    }
                };
                auto desc = [MTLStencilDescriptor new];
                desc.stencilCompareFunction = static_cast<MTLCompareFunction>(f.compare);
                desc.stencilFailureOperation = op(f.fail);
                desc.depthFailureOperation = op(f.depth_fail);
                desc.depthStencilPassOperation = op(f.pass);
                desc.readMask = f.compare_mask;
                desc.writeMask = f.write_mask;
                return desc;
            };
            state.frontFaceStencil = face(d.tests.front);
            state.backFaceStencil = face(d.tests.back);
            [encoder setStencilFrontReferenceValue:d.tests.front.reference
                                backReferenceValue:d.tests.back.reference];
        }
        state.depthCompareFunction = d.tests.depth ? static_cast<MTLCompareFunction>(d.tests.compare)
                                                    : MTLCompareFunctionAlways;
        state.depthWriteEnabled = d.write_depth;
        auto tests = [device newDepthStencilStateWithDescriptor:state];
        if (!tests) fail("indexed_geometry_depth_state");
        [encoder setDepthStencilState:tests];
        pipeline.depthAttachmentPixelFormat = depth.texture.pixelFormat;
        for (size_t i=0; i<textures.size(); ++i)
            pipeline.colorAttachments[i].pixelFormat = textures[i].pixelFormat;
    }

    void finish(std::span<const Snapshot> current, std::vector<Resource>& writes) {
        for (size_t i=0; i<extra.size(); ++i) {
            const auto& t = extra[i];
            std::vector<uint8_t> bytes(t.linear.size());
            [textures[i+1] getBytes:bytes.data() bytesPerRow:t.width*t.pixel_bytes()
                fromRegion:MTLRegionMake2D(0,0,t.width,t.height) mipmapLevel:0];
            for (auto& r : indexed_writeback(t,bytes)) writes.push_back(std::move(r));
        }
        const auto& d = plan.depth;
        if (!d.write_depth && !d.write_stencil) return;
        std::vector<uint8_t> z, stencil;
        if (d.write_depth) z = depth.pixels();
        if (d.write_stencil) stencil = depth.stencil_pixels();
        auto db = indexed_depth_writeback(d,indexed_geometry_depth(plan,current),z,stencil);
        if (d.write_depth) writes.push_back({d.depth.address,std::move(db.depth)});
        if (d.write_stencil) writes.push_back({d.stencil.address,std::move(db.stencil)});
        if (!db.htile.empty()) writes.push_back({d.htile.address,std::move(db.htile)});
    }
};
