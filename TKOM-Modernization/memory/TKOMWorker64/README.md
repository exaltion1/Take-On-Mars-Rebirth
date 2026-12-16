# TKOMWorker64 protocol prototype

This is a separate x64 process and an x86 client harness. It demonstrates the transport shape only; it is not launched by Take On Mars and does not receive game objects or engine pointers.

## Build and validate

    powershell -NoProfile -ExecutionPolicy Bypass -File .\memory\TKOMWorker64\build.ps1

The script builds builds/x64/TKOMWorker64.exe and the x86 builds/x86/TKOMWorker64_tests.exe, then runs the host test. The test starts only its own x64 worker process, exchanges ping and integer-array requests, exercises unsupported, malformed, overflowing and corrupt-checksum errors, confirms the worker remains usable, fills both rings beyond one capacity, drains the responses, and shuts the process down. It does not launch or connect to Take On Mars.

## Wire contract

- One uniquely named Local mapping per session, plus request, response and response-space auto-reset events. The default Windows object ACL applies; names include a random GUID.
- The mapping contains only fixed-width fields and a versioned header. There are no pointers, size_t, compiler-dependent C++ objects or serialized engine classes.
- Two single-producer/single-consumer circular rings use 16 fixed 4 KiB slots. Aligned 32-bit Interlocked indices and memory barriers work across x86 and x64. FNV-1a checksums detect accidental payload corruption; they are not authentication.
- A host may have several request IDs in flight. Event signaling wakes the worker/client, and the response-space event applies backpressure instead of overwriting unread responses.
- Payloads are length-checked; unsupported operations and corrupt checksums return per-request errors while the worker remains alive. The host monitors the process handle and timeout. After a worker crash, discard that session and its outstanding requests, create a fresh mapping/generation and resubmit only work the caller knows is safe to repeat.

The included PING and integer-array addition operations validate framing and transport; they do not represent a useful measured game workload. No IPC performance claim is made. Serialization, payload limits, checksums and backpressure need workload-specific design before this process can justify its copy and synchronization costs.
