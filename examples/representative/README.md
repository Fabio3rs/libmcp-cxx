# Synthetic MCP consumer examples

These fixtures use synthetic application data and the public SDK APIs. Each
profile runs as a self-checking executable and has a CTest entry.

| Profile | Flow |
| --- | --- |
| Assembly editing | Connect before importing a tool descriptor and its nested schema from a JSON file. Submit an edit proposal, complete its Task through an app-owned approval callback, and read the new revision and PNG viewport. |
| Record evidence | Fetch a typed record with image evidence. Inspect the domain error for a missing record, including its code, path and requested ID. |
| Scene panel | Read a scene panel through MCP Apps. Change a schema-constrained brightness parameter, return a PNG capture, and observe the resource update on a legacy HTTP subscription. |
| Signal acquisition | Read acquisition state and numerical values, observe progress, and decode signed 16-bit little-endian samples from a binary resource. |

Build the examples with HTTP enabled to run all four profiles. The first,
second and fourth profiles also build with HTTP disabled and exercise
the client and dispatcher through an in-process transport. The scene panel uses a
loopback listener with the explicit local-development HTTP policy.

```sh
cmake --preset http
cmake --build --preset http --target mcp_representative_consumers --parallel 2
ctest --preset http -R '^example_' --output-on-failure
```

Run a profile directly with the executable and its profile argument. Pass
[the catalog fixture](assembly_catalog.json) after `assembly`. The other
arguments are `record_evidence`, `scene_panel` and `signal_acquisition`.

For a Qt application, the [installed Qt consumer](../qt_consumer) shows
how to submit work to `QThreadPool` and post a typed result back to the
event thread. The assembly fixture represents approval by an application
event, while the Qt example supplies the executor and event-thread
handoff. The scene panel is read by the SDK client in this fixture.
For a browser host, use the [MCP Apps demonstration](../mcp_apps).
