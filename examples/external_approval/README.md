# External approval for a dynamic Task tool

This executable runs a client and server in one process. The application
simulates decisions for `export_project`. No file is exported and no GUI,
network service or HTTP dependency is required.

```sh
cmake --preset stdio
cmake --build --preset stdio --target mcp_external_approval --parallel 2
ctest --preset stdio -R '^example_external_approval$' --no-tests=error
```

## Following an export

1. In [main.cpp](main.cpp), `register_export` attaches an output schema to
   a dynamic definition. The immediate handler returns a tool error if the
   caller uses legacy MCP or omits Tasks in a modern request.
2. With negotiated Tasks the starter validates the arguments and submits a
   `PendingExport`. It owns the handle, a client snapshot and a copy of the
   arguments. No worker waits for a human decision. The demo keeps one
   queue slot to make overflow easy to reproduce.
3. The application takes the pending item and later calls `decide` from
   its event loop. Approval returns structured data. Refusal completes
   the Task with an MCP tool error. A cancelled or expired handle discards
   late decisions. The store rejects a second completion.
4. Closing the queue rejects new submissions and fails queued operations
   outside the queue lock. The application owns work it has already taken.
   Stop accepting work and settle such decisions before destroying the host.

The executable checks the results through `Client::get_task`. For the expiry
check it creates a separate handle in the same store with a 20 ms TTL and
waits for a stop callback. The exported tool uses a 30 minute TTL.

## Adapting the example

Treat `client` as optional presentation data. Use authenticated host identity
and application policy when deciding whether to carry out an action. Check
`task.stop_token()` before starting work and cooperate with cancellation
during execution. The request context and its stop token describe the
original call. The task handle remains usable after the starter returns.

[ApprovalQueue](approval_queue.cpp) bounds the number of waiting items.
An application should also budget retained bytes, drain cancelled entries
and limit simultaneous open dialogs. Use an application operation ID to
deduplicate side effects. A cancellation can race with approval and a
completed export can outlive its MCP record. Check `complete_with_status`
and reconcile any effect separately if the result cannot be stored.
