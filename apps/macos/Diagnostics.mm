#import "Runner.h"

NSString *startupDescription(NSString *launchFlag) {
    if ([launchFlag isEqual:@"--auto"]) return @"Run a package or directory in the session window until a blocker or execution limit.";
    if ([launchFlag isEqual:@"--execute-launch"]) return @"Continue through supported operations until a blocker or execution limit.";
    if ([launchFlag isEqual:@"--execute"]) return @"Stop before the first imported service.";
    if ([launchFlag isEqual:@"--execute-init-env"]) return @"Return from _init_env and stop before atexit.";
    if ([launchFlag isEqual:@"--execute-atexit"]) return @"Register exit handlers and stop before DT_INIT.";
    if ([launchFlag isEqual:@"--execute-dt-init"]) return @"Run constructors and stop when DT_INIT returns.";
    if ([launchFlag isEqual:@"--execute-main"]) return @"Enter main and stop before game-intent initialization.";
    if ([launchFlag isEqual:@"--execute-game-intent"]) return @"Initialize game intent offline and stop before video output.";
    if ([launchFlag isEqual:@"--execute-video-out"]) return @"Open a virtual video output and stop before user service initialization.";
    if ([launchFlag isEqual:@"--execute-user-service"]) return @"Initialize the user service offline and stop before controller initialization.";
    if ([launchFlag isEqual:@"--execute-pad-init"]) return @"Initialize controller support and stop before user lookup.";
    if ([launchFlag isEqual:@"--execute-initial-user"]) return @"Read the offline user ID and stop before opening the controller.";
    if ([launchFlag isEqual:@"--execute-pad-open"]) return @"Open a virtual controller and stop before the controller information query.";
    if ([launchFlag isEqual:@"--execute-pad-info"]) return @"Query virtual controller capabilities and stop before the guest copy.";
    if ([launchFlag isEqual:@"--execute-copy"]) return @"Copy the guest callback table and stop before loading a system module.";
    if ([launchFlag isEqual:@"--execute-sysmodule"]) return @"Load the session's silent NGS2 model and stop at the workspace query.";
    if ([launchFlag isEqual:@"--execute-ngs2-query"]) return @"Return the workspace size and stop before allocation.";
    if ([launchFlag isEqual:@"--execute-allocate"]) return @"Allocate the workspace on the guest heap and stop before system creation.";
    if ([launchFlag isEqual:@"--execute-ngs2-create"]) return @"Create a silent system and stop at the sampler query.";
    if ([launchFlag isEqual:@"--execute-sampler"]) return @"Verify the sampler workspace and create a silent rack.";
    if ([launchFlag isEqual:@"--execute-submixer"]) return @"Check the guest configuration and create a silent submixer.";
    if ([launchFlag isEqual:@"--execute-voices"]) return @"Configure five silent voices and stop at the reverb workspace query.";
    if ([launchFlag isEqual:@"--execute-outputs"]) return @"Check silent routing and stop before thread setup.";
    if ([launchFlag isEqual:@"--execute-threads"]) return @"Check the single-thread limit and guest cleanup.";
    if ([launchFlag isEqual:@"--execute-records"]) return @"Check the guest callback table and the save directory name.";
    if ([launchFlag isEqual:@"--execute-dialogs"]) return @"Initialize the offline services and stop before mounting a save.";
    if ([launchFlag isEqual:@"--execute-missing"]) return @"Check the empty save namespace and guest cleanup.";
    if ([launchFlag isEqual:@"--execute-registration"]) return @"Associate a local UDS context and handle without network access.";
    if ([launchFlag isEqual:@"--execute-graphics"]) return @"Check graphics data permissions before AGC initialization.";
    if ([launchFlag isEqual:@"--execute-agc"]) return @"Check AGC version 13 setup and stop before querying register defaults.";
    if ([launchFlag isEqual:@"--execute-defaults"]) return @"Check public and internal defaults before the driver registration query.";
    if ([launchFlag isEqual:@"--execute-driver"]) return @"Check the unavailable registration result before allocating graphics memory.";
    if ([launchFlag isEqual:@"--execute-direct"]) return @"Allocate, label and map a GPU-readable 4 MiB command buffer.";
    if ([launchFlag isEqual:@"--execute-buffers"]) return @"Check the two command records before the driver owner query.";
    if ([launchFlag isEqual:@"--execute-sync-buffer"]) return @"Check driver registration and a separate 64 KiB synchronization buffer.";
    if ([launchFlag isEqual:@"--execute-display-buffers"]) return @"Check two separate 4K tiled mappings and stop at the attribute request.";
    if ([launchFlag isEqual:@"--execute-display-attributes"]) return @"Check the 80-byte attribute record and the pair of guest buffer descriptors.";
    if ([launchFlag isEqual:@"--execute-register-buffers"]) return @"Register both tiled surfaces with the virtual output. No frames are presented.";
    if ([launchFlag isEqual:@"--execute-create-shader"]) return @"Verify the guest shader header and stop at the driver query.";
    if ([launchFlag isEqual:@"--execute-callback-table"]) return @"Check both callback tables and stop at the counter frequency request.";
    if ([launchFlag isEqual:@"--execute-frequency"]) return @"Verify the guest clock rate and stop at the system status request.";
    if ([launchFlag isEqual:@"--execute-resource-fill"]) return @"Verify the foreground status and the guest resource fill.";
    if ([launchFlag isEqual:@"--execute-resource-lookups"]) return @"Check the two resource callbacks and stop at the heap request.";
    if ([launchFlag isEqual:@"--execute-bulk-copy"]) return @"Verify the 256-entry table copied from the session heap.";
    if ([launchFlag isEqual:@"--execute-application-storage"]) return @"Verify the registered allocator and its application storage clear.";
    if ([launchFlag isEqual:@"--execute-worker-group"]) return @"Verify the startup handshake and distinct stacks of sixteen parked workers.";
    if ([launchFlag isEqual:@"--execute-image-header"]) return @"Check the first image header and stop at the realloc request.";
    if ([launchFlag isEqual:@"--execute-image-inflate"]) return @"Verify guest inflation of the first image against zlib.";
    if ([launchFlag isEqual:@"--execute-image-pixels"]) return @"Verify the first decoded image against all 540 filtered scanlines.";
    if ([launchFlag isEqual:@"--execute-texture-upload"]) return @"Check all 540 uploaded rows and their padding before the guest releases its source image.";
    return @"Run to the selected startup boundary.";
}

// A successful restart probe may end at an unsupported guest call. Keep
// the worker's failure and verification fields intact in its JSON report.
BOOL expectedLaunchStop(NSDictionary *report, NSString *error, BOOL stopRequested) {
    return !stopRequested && [error isEqual:@"worker_exit_1"] &&
        [report[@"executed"] isEqual:@YES] && [report[@"source_unchanged"] isEqual:@YES] &&
        [report[@"texture_source_released"] isEqual:@YES] && [report[@"verified"] isEqual:@NO] &&
        ([report[@"reason"] isEqual:@"service_boundary"] || [report[@"reason"] isEqual:@"unresolved_call"]);
}

// Report only observed progress, even if the selected mode aimed further.
static NSString *progress(NSDictionary *report) {
    if (![report[@"executed"] isEqual:@YES]) return nil;
    if ([report[@"reason"] isEqual:@"texture_upload_mismatch"]) return @"Texture upload verification failed";
    if ([report[@"graphics_submission"] isEqual:@"decoded"] &&
        [report[@"graphics_source"] isEqual:@"live"]) return @"Guest graphics submission decoded";
    NSNumber *workers = report[@"joined_workers"];
    if ([workers isKindOfClass:NSNumber.class] && workers.integerValue > 0)
        return [NSString stringWithFormat:@"Guest workers joined · %@", workers];
    NSNumber *streams = report[@"decoded_streams"];
    if ([streams isKindOfClass:NSNumber.class] && streams.integerValue > 0)
        return [NSString stringWithFormat:@"Streams decoded · %@", streams];
    NSNumber *uploads = report[@"continued_texture_uploads"];
    if ([uploads isKindOfClass:NSNumber.class] && uploads.integerValue > 0)
        return [NSString stringWithFormat:@"Additional texture uploads confirmed · %@", uploads];
    if ([report[@"texture_source_released"] isEqual:@YES]) return @"Texture uploaded and source pixels released";
    if ([report[@"video_buffers_registered"] isEqual:@YES]) return @"Two video buffers registered";
    if ([report[@"agc_initialized"] isEqual:@YES]) return @"AGC version 13 initialized";
    if ([report[@"uds_registered"] isEqual:@YES]) return @"Local UDS context registered";
    if ([report[@"save_dialog_initialized"] isEqual:@YES]) return @"Offline save services initialized";
    if ([report[@"save_dialog_loaded"] isEqual:@YES]) return @"Save dialog module loaded";
    if ([report[@"thread_status"] isEqual:@(0x80020023u)]) return @"Single-thread limit reached";
    if ([report[@"mastering_handle"] isKindOfClass:NSNumber.class]) return @"Silent output rack created";
    if ([report[@"voice_controls"] unsignedIntegerValue])
        return [NSString stringWithFormat:@"Silent voices configured · %@", report[@"voice_controls"]];
    if ([report[@"submixer_handle"] isKindOfClass:NSNumber.class]) return @"Silent submixer created";
    if ([report[@"sampler_handle"] isKindOfClass:NSNumber.class]) return @"Silent sampler created";
    if ([report[@"ngs2_handle"] isKindOfClass:NSNumber.class]) return @"Silent system created";
    if ([report[@"allocation"] isKindOfClass:NSNumber.class]) return @"Guest workspace allocated";
    if ([report[@"ngs2_queried"] isEqual:@YES]) return @"Workspace size returned";
    if ([report[@"ngs2_loaded"] isEqual:@YES]) return @"Silent module loaded";
    if ([report[@"copied"] isEqual:@YES]) return @"Controller callback table copied";
    if ([report[@"pad_info_returned"] isEqual:@YES]) return @"Controller information returned";
    if ([report[@"pad_handle"] isKindOfClass:NSNumber.class])
        return [NSString stringWithFormat:@"Virtual controller opened · handle %@", report[@"pad_handle"]];
    if ([report[@"initial_user"] isKindOfClass:NSNumber.class])
        return [NSString stringWithFormat:@"Offline user ID %@", report[@"initial_user"]];
    if ([report[@"pad_initialized"] isEqual:@YES]) return @"Controller support initialized";
    NSNumber *priority = report[@"user_service_priority"];
    if ([priority isKindOfClass:NSNumber.class])
        return [NSString stringWithFormat:@"User service initialized · priority %@", priority];
    NSNumber *handle = report[@"video_out_handle"];
    if ([handle isKindOfClass:NSNumber.class] && handle.integerValue > 0)
        return [NSString stringWithFormat:@"Virtual video output opened · handle %@", handle];
    if ([report[@"game_intent_returned"] isEqual:@YES]) return @"Game-intent initialization returned";
    if ([report[@"main_entered"] isEqual:@YES]) {
        return [NSString stringWithFormat:@"Entered main · services %@", report[@"main_services"] ?: @"—"];
    }
    if ([report[@"dt_init_entered"] isEqual:@YES]) {
        NSString *stage = [report[@"dt_init_returned"] isEqual:@YES] ? @"DT_INIT returned" : @"Entered DT_INIT";
        return [NSString stringWithFormat:@"%@\nConstructors returned %@ · services %@", stage,
            report[@"constructors_returned"] ?: @"—", report[@"constructor_services"] ?: @"—"];
    }
    if ([report[@"atexit_returns"] unsignedIntegerValue])
        return [NSString stringWithFormat:@"atexit returns %@", report[@"atexit_returns"]];
    if ([report[@"init_env_returned"] isEqual:@YES]) return @"_init_env returned";
    return nil;
}

NSString *diagnostics(NSDictionary *report, NSString *error, BOOL stopRequested) {
    if (!report) return error ?: @"Missing report";
    NSMutableArray *lines = [NSMutableArray array];
    if (stopRequested) [lines addObject:@"Stop requested"];
    NSString *reason = [report[@"reason"] isKindOfClass:NSString.class] ? report[@"reason"] : nil;
    if ([reason containsString:@"_shader_tool_"] || [reason isEqual:@"realtime_shader_compiler_unavailable"])
        [lines addObject:@"Check the shared shader tools in the build’s shader-tools directory or PS5_WINDOW_SHADER_TOOLS."];
    if ([reason containsString:@"realtime_shader_index"])
        [lines addObject:@"Check the prepared optimized/index.json beside the build. Repair the index or use a clean build with shared shader tools."];
    if (NSString *observed = progress(report)) [lines addObject:observed];
    NSDictionary *descriptor = report[@"descriptor"];
    for (NSString *key in @[@"title", @"title_id", @"version", @"entry"]) {
        if ([descriptor[key] length]) [lines addObject:descriptor[key]];
    }
    for (NSString *key in @[@"track", @"status", @"last_stage", @"reason", @"executed",
                            @"verified", @"nid", @"service_count", @"module", @"provider", @"target", @"slot", @"guest_pc", @"fault_address", @"resume_pc",
                            @"return_pc", @"texture_source_released", @"continued_libc_calls",
                            @"continued_texture_calls", @"continued_texture_rows", @"continued_texture_uploads", @"created_pixel_shaders",
                            @"decoded_streams", @"joined_workers", @"init_env_returned", @"atexit_returns",
                            @"graphics_submission", @"graphics_source", @"queue_id",
                            @"sequence", @"submit_pc", @"command_words", @"resource_count",
                            @"graphics_error", @"capture_file",
                            @"callbacks_returned", @"dt_init_entered", @"dt_init_returned",
                            @"constructors_returned", @"constructor_services",
                            @"main_entered", @"main_services", @"game_intent_returned", @"video_out_handle", @"user_service_priority",
                            @"pad_initialized", @"initial_user", @"pad_handle", @"pad_info_returned", @"copied", @"ngs2_loaded", @"ngs2_queried", @"allocation", @"ngs2_handle", @"sampler_handle", @"sampler_queried",
                            @"submixer_handle", @"submixer_queried", @"rack_info_returned", @"voice_returns", @"voice_controls",
                            @"reverb_handle", @"mastering_handle", @"play_events", @"thread_status",
                            @"video_buffers_registered", @"agc_initialized", @"uds_registered", @"save_dialog_loaded", @"save_data_initialized", @"common_initialized", @"save_dialog_initialized",
                            @"verified_prefixes", @"prefix_dispatches",
                            @"execution_slices", @"dispatch_count", @"elapsed_us",
                            @"relative", @"eager", @"plt", @"deferred", @"source_unchanged"]) {
        id value = report[key];
        if (!value || value == NSNull.null) continue;
        if ([key hasSuffix:@"_pc"] || [key isEqual:@"fault_address"]) value = [NSString stringWithFormat:@"0x%llx", [value unsignedLongLongValue]];
        else if (CFGetTypeID((__bridge CFTypeRef)value) == CFBooleanGetTypeID()) value = [value boolValue] ? @"yes" : @"no";
        [lines addObject:[NSString stringWithFormat:@"%@  %@", key, value]];
    }
    constexpr NSUInteger limit = 12;
    NSUInteger additional = 0;
    for (NSString *blocker in report[@"blockers"]) {
        if ([blocker isEqual:report[@"reason"]]) continue;
        if (++additional <= limit) [lines addObject:blocker];
    }
    if (additional > limit)
        [lines addObject:[NSString stringWithFormat:@"%lu more blockers", additional - limit]];
    if (error) [lines addObject:error];
    return [lines componentsJoinedByString:@"\n"];
}
