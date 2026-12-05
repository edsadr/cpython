# Protocol

The N|Solid Console's protocol for agents, copied unchanged from the
Console's `packages/proto/proto`. The agent generates its C++ code from these
files at build time, and the tests their Python code.

They are N|Solid's `grpcagent` protocol plus OpenTelemetry's. Fields that
only the Console's copy has take tags from 1000 up, so a field N|Solid adds
never takes their tags: `InfoBody.runtimeName`, `runtimeVersion` and
`runtimeFlags`; `Package.ecosystem`, `dependencyNames` and `modules`;
`ProfileArgs.heap_census` and `CPUProfileArgs.sample_interval_us`;
`Asset.format`; `BlockedReason`, `BlockedLoopBody.reason` and
`gil_holder_thread_id`, `UnblockedLoopBody.reason` and `Stack.module`; and
`ReconfigureBody.gilHoldThreshold` and `asyncioTracking`.

To refresh them, copy the Console's directory over this one, keeping this
file, and record where they came from in `SOURCE`:

```sh
cp -r <console>/packages/proto/proto/. NSolid/proto/
git -C <console> rev-parse HEAD > NSolid/proto/SOURCE
```

Don't edit them here: a change goes to the Console first.
