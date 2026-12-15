// Included inside LiveApp. Only the explicit generated probe drives input.
- (void)probeConnected:(std::shared_ptr<ps5::macos::RuntimeChannel>)channel {
    if (_previousDisplay || !_previousChannel.expired() || channel->submitted() > 2) {
        fprintf(stderr, "stale_runtime_session\n");
        exit(1);
    }
    auto initial = _input.keyboard->sample(0);
    if (initial.buttons || initial.left_x != 128 || initial.left_y != 128) exit(1);
    _previousDisplay = _display;
    _previousChannel = channel;
}

- (void)probeFrame {
    auto count = [_metrics[@"presented"] unsignedLongLongValue];
    auto session = [_metrics[@"session"] unsignedLongLongValue];
    if (!session || session == _priorSession || _displayError || _viewport.hidden) exit(1);
    if (!_smokeStep) {
        if (count == 1) {
            _input.keyboard->key(2, true);
            [self togglePause:nil];
            if (!_runner.paused || !_display.paused || !_input.hidden) exit(1);
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC),
                           dispatch_get_main_queue(), ^{
                if ([self->_metrics[@"presented"] unsignedLongLongValue] != 1) exit(1);
                [self togglePause:nil];
                if (self->_runner.paused || self->_display.paused || self->_input.hidden) exit(1);
            });
        } else if (count == 3) {
            _priorSession = session;
            _input.keyboard->key(49, true);
            [self stop:nil];
        }
        return;
    }
    switch (count) {
        case 1: _input.keyboard->key(2, true); break;
        case 20: _input.keyboard->key(2, false); break;
        case 30: {
            _testController = [[PS5ControllerInput alloc] initWithKeyboard:_input.keyboard];
            _testDevice = GCController.controllerWithExtendedGamepad;
            [_testController selectFrom:@[_testDevice]];
            auto pad = _testDevice.extendedGamepad;
            if (!pad.valueChangedHandler) exit(1);
            [pad.buttonA setValue:1];
            pad.valueChangedHandler(pad, pad.buttonA);
            break;
        }
        case 50:
            [_testController selectFrom:@[]];
            if (_testDevice.extendedGamepad.valueChangedHandler) exit(1);
            _testController = nil;
            _testDevice = nil;
            break;
    }
}

- (void)runtimeDone:(NSDictionary *)report error:(NSString *)error stopped:(BOOL)stopped {
    if (!_smokeStep && stopped && _priorSession && !_displayError && !_quitting) {
        ++_smokeStep;
        [self awaitRelease];
        return;
    }
    if (!_smokeStep || stopped || error || _displayError || ![report[@"generated"] isEqual:@YES] ||
        ![report[@"executed"] isEqual:@NO] || ![report[@"moved"] isEqual:@YES] ||
        ![report[@"action"] isEqual:@YES] || ![report[@"released"] isEqual:@YES] ||
        ![report[@"submitted"] isEqual:@120] || ![report[@"presented"] isEqual:@120] ||
        ![_metrics[@"presented"] isEqual:@120] || ![_metrics[@"peak"] isEqual:@2] ||
        !([_metrics[@"fps"] doubleValue] > 0)) {
        NSLog(@"runtime probe failed %@ %@ %@ %@", _displayError, error, report, _metrics);
        exit(1);
    }
    _probeResult = @{@"worker": report, @"viewport": _metrics, @"restarts": @1,
                     @"cancelled_session": @(_priorSession), @"released_sessions": @2};
    [self awaitRelease];
}

// Give autorelease pools and already committed Metal commands time to drain.
// Never derive a release from a window simply being hidden.
- (void)awaitRelease {
    _releaseAttempts = 0;
    [self performSelector:@selector(checkRelease) withObject:nil afterDelay:0.01];
}

- (void)checkRelease {
    if (_previousDisplay || !_previousChannel.expired() || !_resources.released()) {
        if (++_releaseAttempts == 200) {
            fprintf(stderr, "runtime_resources_retained display=%d channel=%d executor=%d textures=%d,%d\n",
                    !!_previousDisplay, !_previousChannel.expired(), !_resources.executor.expired(),
                    !!_resources.textures[0], !!_resources.textures[1]);
            exit(1);
        }
        [self performSelector:@selector(checkRelease) withObject:nil afterDelay:0.01];
        return;
    }
    if (!_probeResult) return [self restartRuntimeProbe];
    if (_viewport.hidden || !(_viewport.lastPresentedTime > 0)) exit(1);
    auto result = _probeResult;
    NSData *json = [NSJSONSerialization dataWithJSONObject:result options:0 error:nil];
    if (!json || fwrite(json.bytes, 1, json.length, stdout) != json.length) exit(1);
    putchar('\n');
    exit(0);
}

- (void)restartRuntimeProbe {
    if (_busy || _display || _quitting || !_input.hidden || !_viewport.hidden) exit(1);
    [self run:_launch];
}
