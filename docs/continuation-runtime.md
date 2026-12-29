# Deferred Continuations for Effect Operations

This specification defines the `suspend` modifier for effect operations and the
runtime contract that allows a handler to complete such an operation after the
native call stack that initiated it has returned. It builds on Ryo's existing
effect dispatch, `control`, `resume`, continuation, and cleanup semantics.

The execution provider is a library and is the executor for suspended
computations. It drives native requests, polls for completion, and chooses when
and where ready continuations run. The language runtime and compiler provide
the private ABI needed to preserve and restore a continuation, but do not run a
separate scheduler or prescribe an operating-system mechanism. The execution
module exposes only an opaque `Task` handle for native completion and
cancellation.

The terms **MUST**, **MUST NOT**, **SHOULD**, and **MAY** state normative
requirements.

## 1. Scope and semantic boundary

An effect operation declared with `suspend` permits its selected handler to
transfer the current continuation to an execution provider. The handler MAY still
complete synchronously. The modifier describes a possible control-flow
transfer, not a promise that each invocation will wait.

A call to a suspend operation remains an ordinary expression. It has the
operation's declared result type and contributes the same effect to the
enclosing `uses` row as any other operation of that effect. Once completed, the
expression produces exactly one result or follows a declared error path.

Effect selection, handler masking, forwarding, `catch`, and `defer` retain their
existing rules. A resumed continuation uses the handler environment captured
for that continuation. Resumption does not perform a new effect lookup.

An operation that is not declared `suspend` MUST NOT detach its continuation.
Error operations MUST NOT be declared `suspend`, and `suspend` MUST NOT be
combined with `noreturn`.

The language guarantees in this specification cover operation results, effect
rows, handler dispatch, continuation abandonment, and cleanup. The private ABI
and frame rules constrain compiler/runtime implementations. Polling policy,
native request formats, and worker selection remain provider responsibilities.

## 2. Declaration and checking

The effect-operation grammar is:

```ebnf
effect_operation ::= ["pub"] ["suspend"] identifier [type_params]
                     "(" [parameter_list] ")" [return_type] ";"
```

For example:

```ryo
pub type Process effect {
    pub wait(handle: ProcessHandle) ExitStatus;
    pub suspend wait_with_output(handle: ProcessHandle) Output;
}
```

Every invocation of a suspend operation MUST be checked as if its selected
handler could detach the continuation, even when a particular handler completes
inline. The compiler MUST verify that values and handler state needed after the
operation can remain valid for the full continuation lifetime. A runtime
provider MUST NOT extend a borrow or repair a lifetime that the language has
not established.

A `func` implementation resumes the handled operation with its returned result
under the ordinary function-handler rules. It MUST NOT itself detach that
operation's continuation. Calls made by its body MAY independently suspend. A
`control` implementation MAY resume synchronously, or it MAY use the runtime
protocol in this specification. Only a `control` implementation can transfer
the operation's continuation.

The compiler tracks whether a callable may suspend as an internal calling
property. It is inferred through direct calls to a fixed point and is retained
for indirect calls through function values. The property is part of the
compiler's callable representation and MUST survive storage, assignment,
return, closure capture, generic specialization, and indirect invocation. A
conversion or adapter MUST NOT erase it or select a calling convention that
cannot preserve the continuation's lifetime requirements. This property is not
an effect-row member and does not add a source-level effect value. Source-level
function type compatibility MUST NOT erase the per-value property. A C ABI
callable MUST NOT suspend across the C boundary.

## 3. Invocation and detachment

When a suspend operation is invoked, its selected handler has one of three
valid invocation outcomes:

| Outcome | Semantics |
| --- | --- |
| Resume | The handler supplies the operation result with `resume(value)` and execution continues at the operation's call site. |
| Abandon | The handler completes or abandons the handled computation under the existing `control` result rules. |
| Detach | The handler transfers the invocation to an execution provider. The provider later resumes it or cancels it under this specification. |

Detachment is a distinct terminal outcome for the current handler invocation.
It is neither normal completion of the handled computation nor ordinary
continuation abandonment. After a successful detachment, the handler MUST NOT
resume or otherwise access that invocation. The runtime becomes responsible
for the transferred continuation.

The source-level handler does not construct a continuation value or pass a
native stack address. The compiler supplies an opaque invocation record through
the private handler ABI. The runtime ABI provides an operation that consumes
that record and transfers its continuation to the execution provider. The
invocation remains stack-owned if that transfer fails. In that case, the
provider MUST either produce a valid operation result synchronously, raise a
declared typed error, or follow its documented fatal runtime policy. It MUST
NOT expose the invocation to asynchronous completion handling.

Before a provider exposes a request to a native driver, it MUST have completed
the ownership transfer and made the request record visible to completion
handling. A completion callback MUST NOT observe a request ID before its record
has been published. A provider MAY first attempt a nonblocking operation and
resume inline when it completes immediately.

## 4. Typed suspending effects

Ryo does not define a universal asynchronous request effect. A domain module
owns the operation parameters and result type:

```ryo
pub type Process effect {
    pub wait(handle: ProcessHandle) ExitStatus;
    pub suspend wait_with_output(handle: ProcessHandle) Output;
}

pub type Timer effect {
    pub suspend sleep(duration: Duration);
}
```

A suspending operation keeps its ordinary typed arguments. The compiler knows
the result layout and the continuation point from the operation's static type.
The `std/task` module provides only the opaque task bridge used by a control
implementation:

```ryo
pub func suspend_current[T]() T;
pub func current_task[T]() Task[T];
pub func complete[T](task: Task[T], value: T) bool;
pub func cancel[T](task: Task[T]) bool;
```

A control implementation calls `suspend_current[T]`, submits
`current_task()` to its native driver, and returns the placeholder result. The
compiler-generated handler wrapper suppresses that placeholder while the task
is detached. A later `complete` supplies the typed result to the saved
continuation. Domain code owns validation, native handles, error effects, and
resource cleanup.

## 5. Private runtime task ABI

The compiler and execution provider share three runtime actions. Their concrete
symbols and calling convention are private to the compiler/runtime pair.

### 5.1 Detach

`detach_current` captures the current task invocation and publishes a pending
record. The record contains the opaque continuation invocation, its result
layout, and the continuation owner. Publication transfers ownership to the
provider. A provider MUST submit native work only after publication succeeds.

The invocation is a named ABI record shared by LLVM lowering and the runtime.
Providers MUST treat it as opaque. It contains continuation pointers, scope,
result storage, suspension status, output storage, result size, result
alignment, and a compiler generated result signature. The provider never
constructs this record or interprets its signature.

### 5.2 Completion

`complete` claims a task ID at most once. It validates the result size, copies the
value into the compiler-provided result storage, and invokes the saved
continuation on the completing worker. An unknown, stale, already completed,
or cancelled task returns `false` and does not access continuation storage.

The completion ABI carries the result size, alignment, and compiler generated
result signature. The runtime accepts the completion only when all three values
match the suspended operation record. `current_task[T]` obtains the signature
from that record and stores it in the opaque `Task[T]` value. The signature is a
module-local compiler token, not a source-level type representation.

The result is typed by the operation's static result type. The provider MUST
construct a valid Ryo value before calling `complete`.

### 5.3 Cancellation

`cancel` claims a suspended task and invokes its continuation in cancellation
mode. The callback runs the compiler generated cleanup path. The continuation
owner is released after cleanup returns. A completion racing with cancellation
can claim the task only when it wins the same atomic ownership transition. A
late completion is rejected and cannot access the cleaned continuation.

`Task[T]` is opaque source-level state whose type parameter binds the result
type of the suspended operation. Providers may store its ID in native driver
state, but source code cannot inspect or construct a continuation frame.

## 6. Continuation frame and lifetime

The compiler determines the frame layout, size, and alignment. A frame contains
only the state needed to continue the suspended computation, including as
applicable:

- the resume site and continuation callback;
- live local slots and SSA values;
- operation result storage;
- pending `defer` registrations and cleanup state;
- handler environments needed by the resume or cleanup paths;
- metadata required to release the frame.

The execution provider MUST treat the frame as opaque. It MUST NOT inspect local
values, interpret MIR, or make source-level dispatch decisions.

Persistent state MUST NOT contain a pointer to storage whose lifetime ends
before resumption or cleanup. A borrow MAY be retained only when its established
lifetime covers the full suspended continuation. Mutable borrows and provider
state MUST obey Ryo's ownership and aliasing rules for the same duration.
Values that MUST outlive the current stack scope are moved or copied according
to ordinary value semantics. If the required lifetime cannot be established,
the program is invalid.

The saved handler environment is the continuation's lexical effect-dispatch
state, including active handler values, masks, and completion routes needed by
resumption or cleanup. It MUST preserve the active dispatch chain. Provider
state is the runtime implementation's own event-loop, native-driver, allocator,
and scheduling state. It is governed by the provider's lifecycle contract and
is not implicitly part of a handler environment.

Provider state used during completion, resumption, or cleanup MUST remain valid
until those paths finish. A provider MUST NOT retain an unproven borrow of its
own stack-local state.

The compiler-generated frame layout and invocation record are implementation
details. They MAY change between compiler/runtime versions.

A continuation frame MAY consist of multiple compiler-managed frame
allocations and links for nested functions and handlers. The pending record is
the sole external owner of the complete frame graph needed for the suspended
computation. Any links within that graph MUST be non-owning links or be included
in the same ownership transfer. A reference outside the graph is permitted only
when its owner is independently alive for the full continuation lifetime.
Owning frame links MUST NOT form a cycle.

## 7. Ownership state machine

Each detached request has one logical owner and follows this state machine:

```text
StackOwned --detach failure--> StackOwned
StackOwned --detach commit--> Suspended
Suspended -> Resuming -> Completed
Suspended -> Cancelling -> Cleaned
```

`PendingRecord` denotes the ownership-bearing runtime record. `StackOwned` means
the current handler still owns the invocation. A successful detach changes
ownership to `Suspended`.
The pending record is the sole owner of the frame graph, result storage,
persistent handler environment, cleanup state, and allocator metadata. The
operating-system request owns only the request ID.

Completion and cancellation compete for the same pending state. At most one
event MAY claim `Suspended`, changing it to `Resuming` or `Cancelling`. Only
the successful claimant MAY access the frame. Other events MUST NOT access it.
A completion winner invokes the callback in `Resuming` and changes the record
to `Completed` after the callback returns. A cancellation winner enters
`Cancelling`, runs the cleanup path, and changes the record to `Cleaned` after
cleanup returns. Cancellation MUST NOT revoke a record after completion has
claimed it.

While a completion callback is `Resuming`, its record owns the frame graph until
the callback completes, abandons the computation, or commits a new detachment.
When the resumed computation suspends again, the new request receives a new
logical pending record. At the new detachment commit point, ownership of every
retained frame and handler-completion route transfers to the new record. The
old record MUST release only metadata and storage that were not transferred,
then enter `Released`. If the implementation reuses frame storage, that reuse
MUST be part of the same exclusive ownership transfer. A frame MUST NOT be
owned by both records.

While cancellation is `Cancelling`, the record owns the remaining cleanup
chain. Cancellation cleanup MUST NOT suspend. The runtime rejects a detach
attempt while cancellation cleanup is active. This restriction prevents a
cancellation path from creating a recursive chain of asynchronous cleanup
records.

The provider MUST ensure that a late or duplicate native completion cannot
access a frame after cancellation or release. A request ID is unique within
its execution provider instance for as long as a native completion may refer to
it. The provider MUST prevent a stale completion from matching a new request.
An implementation MAY use a generation component, quarantine IDs, or another
mechanism. It MUST NOT reuse an ID while an old completion can still refer to
that ID.

## 8. Completion, one-shot behavior, and dispatch

The provider dequeues a completion notification and calls the private
completion ABI on the worker chosen to run the continuation. The ABI claims the
pending record, then invokes the saved continuation callback with the typed
outcome. The callback resumes the operation expression at its saved site and
continues through the captured handler environment. It does not repeat the
effect call or look up a new handler.

The continuation is one-shot. A second completion, a completion after
cancellation, or a second attempt to resume the same invocation MUST NOT execute
the continuation or access its frame. The compiler checks statically visible
repeated `resume` operations. The runtime's atomic ownership transition checks
completion/cancellation races and duplicate callbacks.

The ordering of independent ready records is unspecified unless a provider
defines a stronger ordering guarantee. Each individual request still observes
the one-shot rules above.

## 9. Cancellation and cleanup

Cancellation is a provider-level decision to abandon a detached continuation.
It does not manufacture a value of type `T`. A program that needs a
source-visible cancellation result MUST represent it in the operation's result
or declared error effects. A provider-specific cancellation interface MUST
identify the computation boundary being abandoned and the event that
authorizes its cancellation. The provider MUST cancel only after that event
occurs. If the provider contract does not authorize abandonment, the provider
MUST complete the request with a valid `T` or a declared typed error.

Cancellation MUST claim a request only while it is `Suspended`. If completion has
already claimed the record, completion wins and the continuation runs. If
cancellation wins, a later native completion is discarded by request ID
without touching the frame. Cancellation abandons the entire captured
continuation, including the code after the suspended operation and the caller
continuations represented by its frame graph. That code does not execute, and
the computation does not complete through a normal function return. The
compiler-generated abandonment path runs cleanup for every scope exited by the
abandonment. The handled computation does not receive a normal boundary result,
and its normal completion path after the suspended operation does not run. Only
cleanup and the language's defined abandonment handling execute. Cancellation
does not invent a boundary result. Cancelling a native operation and cancelling
the Ryo continuation are distinct actions. A native cancellation notification
alone does not abandon the continuation.

Cancellation follows Ryo's ordinary continuation-abandonment and scope-exit
rules. The compiler-generated cleanup path runs pending defers in their normal
last-in, first-out order and preserves their ordinary effect and error
semantics. The runtime does not reorder or directly execute user cleanup.
Cleanup state is consumed at most once. The frame, handler environment, and
provider resources remain owned until cleanup completes. The frame is then
released exactly once. An error raised during cleanup follows the captured
handler and `catch` rules. Errors are not aggregated into a runtime-specific
result.

Cleanup during cancellation MUST NOT suspend. If a cleanup implementation
attempts to detach, the runtime rejects the attempt and applies the provider's
documented fatal policy. Cleanup is complete only after all synchronous cleanup
actions have returned.

If an error raised during cleanup escapes the cancelled computation, the
provider MUST report it through the existing unhandled-error policy. It MUST
still release the record and frame exactly once after cleanup has finished.

A provider shutdown MUST close request registration atomically with respect to
the detachment commit point. A request whose detachment commits before
registration closes is accepted and MUST be drained or completed with a
declared shutdown error when its caller is still live. A request whose
detachment has not committed when registration closes MUST be rejected
before detachment through a declared error path. Shutdown MUST wait for every accepted record and every `Resuming` or
`Cancelling` callback that depends on provider state. This includes records whose callback detached again before registration closed. Shutdown MUST NOT
silently abandon a live continuation. The provider MUST keep its state alive
until all completion, error, and cleanup paths have finished and no late
callback can access released state. A request whose enclosing computation was
already abandoned may be cancelled under the rules above.

## 10. Scheduling and threads

The execution provider owns its pending table, ready queue, polling policy, and
worker selection. Queue entries contain request IDs and provider-owned
completion data, not continuation frames. The pending table owns the opaque
continuation record associated with each request. These records are not
source-visible task objects.

A provider MAY resume a continuation on another worker only when both the
captured values are transferable under Ryo's ownership and thread-safety rules
and the captured handler environment permits execution on that worker. The
provider MUST also satisfy the thread-affinity requirements of any
provider-owned state needed by the continuation. Provider state may have
thread affinity independent of the values stored in the frame. The provider
MUST preserve that affinity when any captured state is not transferable.
Detachment MUST complete before a continuation is transferred between threads.

The completion ABI is safe for concurrent completion and cancellation attempts
as defined by the ownership state machine. A native callback MAY post an
outcome from any native thread to the provider's ready queue. It MUST NOT call
the completion ABI or a Ryo continuation directly from its native callback
stack. The provider-selected worker calls the completion ABI after dequeuing
the event. The ABI runs the continuation on that worker and does not schedule
work independently.

## 11. FFI boundary

An asynchronous native library MAY retain a runtime request ID and native
request data whose lifetime the provider has established. It MUST NOT retain a
Ryo stack address, continuation frame pointer, or source-level `resume` target.
It reports completion to the provider's event queue. A provider-selected worker
converts the completion data to a typed outcome and invokes the private runtime
completion ABI.

Native callback data MUST remain valid until the provider has converted or
moved it into the typed completion outcome. A callback's temporary pointer
does not acquire an extended lifetime by being passed to the runtime.

This private completion ABI is the only supported path from an asynchronous
native callback to a detached Ryo continuation. It is separate from ordinary C
imports, exports, and callbacks. A Ryo function exported through the C ABI
MUST NOT suspend across its wrapper. See [C Interoperability](c-interop.md) for
the ordinary C boundary rules.

## 12. Allocation and provider failures

Frame allocation failure occurs before ownership leaves the current handler.
The provider MUST preserve the original invocation and report the failure
through an error effect declared by the handler, or follow its documented fatal
runtime policy. It MUST NOT expose a partially initialized frame or a request
without an owner.

If native submission fails after registration, the provider completes the
registered request with a declared error outcome. If the operation's result
type represents failure directly, the provider MAY instead complete with that
valid result. In either case, the callback uses the compiler-generated typed
ABI and the request is consumed once.

Every allocated frame and pending record has exactly one release path. A
failed detach MUST release only storage that was never published. Completion,
cancellation, cleanup failure, and provider shutdown MUST NOT release the same
frame more than once.

## 13. Synchronous fast path

A execution provider SHOULD attempt an immediately available result before
detaching. Inline completion is available only when the operation result or a
declared error is fully known before the current handler invocation returns,
and no native work remains that can later report completion for that request.
In that case, the provider resumes through the ordinary continuation path and
does not allocate a persistent frame. If a synchronous probe reports that the
operation is pending, the provider MUST commit detachment and publish the
pending record before submitting or exposing the request to any native driver
that may complete asynchronously.

The compiler MAY retain existing direct-call and lexical-continuation
optimizations for operations that cannot suspend. Effect rows have no runtime
representation in either case.
