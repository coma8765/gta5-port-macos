# Shader queue handoff

Capture `auto owner = queue.session()` once at startup. Carry it with the
submission through compilation and replay. Connect the session stop signal
to `queue.cancel(owner)`. The next session can reuse the same queue,
sequence and ordinal. Never fetch a new token to finish an old request.

1. Submit immutable inputs with `queue.prepare_async(owner, request)`.
   Use exact keys covering code, specialization, layout, toolchain and
   device wherever those can vary. Give proof-bearing requests a unique
   `submission` ID per immutable submission. The existing renderer embeds
   the sequence in its keys and permits one outstanding submission.
2. The compiler receives a stop token and the first index of each new key.
   Return one result per index. Keep staged output private and validate it
   against the original draws. Exceptions fail all joins for that batch
   and free the keys for retry.
3. Keep the future alive while using the reference from
   `queue.wait_until(future, deadline)` (steady clock). A timeout closes
   the originating session with `shader_queue_timeout`. The existing
   renderer can continue to use the ordinary future waits and `get()`.
4. Guard cache writes, store updates, error reports and ordered frame
   completion with `queue.publish(owner, commit)` even after a wait. The queue
   runs the commit synchronously while excluding close, or returns false
   without calling it. Discard rejected output. Stage expensive work first.
   Keep the commit short and never reenter the queue or wait inside it.

Cancellation settles pending futures immediately, including active work.
The compiler may still be unwinding. Keep its inputs and dependencies
alive until it returns. Have the external owner disconnect stop callbacks
and call `shutdown()` before destroying borrowed state. Shutdown joins all
workers, may be repeated and permanently ends admission. Never call it
from a compiler or stop callback.

## Scheduling

The default queue keeps one compiler owner for the serial exporter and
mutable renderer cache. For independent compilers use
`ShaderQueue<Result>(capacity, total_jobs, stage_jobs)`. Match `stage_jobs`
to the compiler's actual parallelism. Eight jobs with four stage workers
per compiler allow two simultaneous batches. Capacity bounds distinct
pending keys, including active ones. Submit separate batches for work that
can finish independently. Set `first_draw` to the earliest draw that needs
the batch. An earlier join promotes queued work. Running work continues
and the renderer controls draw order.

Run the generated tests without a game, GPU or CPU backend.

```sh
cmake -S . -B build-queue -DPS5_CPU=OFF
cmake --build build-queue --target live_shader_queue_test
ctest --test-dir build-queue -R '^live[.]shader[.]queue$' --no-tests=error --output-on-failure
```
