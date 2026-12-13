# AutomationSession ownership and cleanup

Cleanup is a library responsibility. Applications should normally let
`AutomationSession` own the full lifecycle and avoid manual shutdown code.

## Ownership model

| Owner | Resource | Responsibility |
| --- | --- | --- |
| `SessionGuard` | HTTP WebDriver session | Ends the browser session on scope exit. |
| `ClientGuard` | BiDi client and subscriptions | Clears subscriptions and disconnects BiDi. |
| `IoContextRunner` | `io_context`, work guard, worker threads | Keeps work alive, stops execution, and joins workers. |
| `AutomationSession` | Guards, runner, context, configured handlers | Coordinates startup, workflow, waiting, and destruction order. |
| `NetworkInterceptHandler` | Intercept and event subscriptions | Removes interception state during cleanup. |

RAII wrappers are non-copyable where duplicate ownership would be ambiguous.
Any direct low-level setup must keep its guards alive longer than the
operations and callbacks they protect.

## Normal shutdown

`run()` completes the user workflow and waits up to the configured
pending-operation timeout. The BiDi connection and browsing context are reused
by subsequent successful workflows. Commands that outlast the wait stay active
until they complete or are cancelled.

Explicit cleanup and destruction release resources in this order.

1. Reject new commands and cancel outstanding ordinary commands.
2. Remove configured interceptors and release preload scripts and context state.
3. Remove subscriptions and close the BiDi WebSocket.
4. Release the executor runner, stopping and joining its workers when owned.
5. End the owned HTTP WebDriver session.

This order keeps the executor and browser session available while asynchronous
cleanup still needs them. When destruction starts on the session's executor,
the shutdown worker coordinates cleanup and joins owned I/O workers. A borrowed
`io_context` stays under the caller's control and must remain running until
cleanup finishes.
If a caller retains a `Client` or `BiDiSession` handle, the owned context
allocation remains available for destruction of that handle and its transport
after the I/O threads have joined.

## Failure paths

Workflow exceptions are preserved and rethrown after BiDi cleanup. A later
`run()` reconnects through the existing HTTP session. Cleanup code logs
failures, and destructors remain `noexcept`.
Timeout and cancellation paths must remove their pending handler and cancel the
associated timer so a late response cannot complete an abandoned operation.

Do not block an Asio handler with `future::get()`, join an I/O thread from
itself, or rely on a detached thread. A synchronous wait belongs only at the
outer application boundary.

## Application guidance

- Prefer `AutomationSession::run()` over assembling shutdown callbacks.
- Keep subscription handles in the scope where events are required.
- Capture callback state by value or by an owner with a demonstrably longer
  lifetime.
- Use explicit early `cleanup()` only when the application must release BiDi
  resources before the session object leaves scope.
- Never stop the session's owned `io_context` through the `client()` escape
  hatch.

See `include/bidi/guards.hpp`, `include/bidi/io_context_runner.hpp`, and
`include/bidi/automation_session.hpp` for the exact contracts.
