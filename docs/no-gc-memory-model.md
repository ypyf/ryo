# Ryo No-GC Memory Model

This document defines Ryo memory semantics, ownership boundaries, Borrow rules, destruction order, and raw-pointer boundaries. Ryo is an independent language with an independent runtime. The compiler and runtime are implemented in C++, and code generation uses LLVM. This document defines the memory behavior of the language.

## 1. Language Boundary

The language contains scalar types, the zero-tuple type `()`, structures, parameterized enum types, local variables, single-value-returning functions, blocks, `if/else`, `while`, `break`, `continue`, variant `switch`, stack construction, heap allocation, Owned Move, Borrow, raw pointers, and Drop. A structure literal `T{...}` constructs a `T` in the destination storage selected by the surrounding expression; its Copy or Owned category follows the type declaration. `new(T{...})` constructs an Owned `T` in process Heap storage. Structure fields may contain Copy values, Owned values, or Borrow values, and every field must be initialized. A recursively owned structure definition is a compile-time error.

Multiple return values, a built-in `error` type, `nil` Owned values, slices, maps, arrays, interfaces as runtime values, closures, `defer`, `go`, channels, Shared handles, arenas, pools, global variables, and partial moves are not part of the language. Interface declarations and static constraints are defined in [Interfaces](interfaces.md). The compiler rejects constructs outside these definitions. `string` is a Copy type for immutable UTF-8 strings; string concatenation and dynamic string construction are not defined. `panic()` has type `Never` and terminates control flow. `-panic=abort|unwind` selects one panic mode for the entire compilation unit; the default is `abort`.

## 2. Values and Ownership

Scalar types and `*T` are Copy types. The zero-tuple value `()` owns no resource. A user-defined structure, enum, or new type is Copy only with an explicit `func (T) Copy() {}` marker and Copy stored values; otherwise it is Owned or Move-only according to its representation. A non-Copy structure type `T` is Owned and represents the unique responsibility for destroying its Heap object. A structure with the Copy marker is transferred by value and has no unique ownership responsibility. Moving an Owner between variables, parameters, return slots, structure fields, and variant payloads transfers ownership and immediately invalidates the source location. Copy assignment copies the value. Copying a raw pointer copies only its address. Borrow never transfers ownership.

`T{...}` constructs `T` in the current stack or temporary destination and returns an Owned `T`. `new(T{...})` constructs `T` on the process Heap and returns an Owned `T`. Allocation failure terminates the process immediately and runs no Drop. A successfully constructed object is destroyed by its Owned value. Move does not change the object address. Allocation and release metadata are not part of the source-level object layout.

| Operation | Copy | Owned `T` | Borrow |
| --- | --- | --- | --- |
| Variable assignment | Copy | Move; source becomes invalid | `&T` copies; `&mut T` transfers the Borrow and invalidates the source Borrow |
| Function argument | Copy | Move to the parameter | Shared for `&T`; exclusive reborrow for `&mut T` |
| Function return | Copy | Move to the caller | Transfer the Borrow and its dependency set to the caller |
| Structure-field construction | Copy | Move into the field | Store the Borrow and its dependency set in the field |
| `drop(x)` | No operation | Destroy the object; `x` becomes invalid | End the Borrow only after no dependent value remains live |

Reading, Borrowing, or dropping a moved source is a compile-time error. A moved local variable may be assigned a new value; before that assignment the location is uninitialized, and after successful right-hand-side evaluation it becomes valid again. An entire structure may be moved. An Owned field cannot be moved out independently. An Owned field may only be Borrowed or replaced as a whole. Field assignment evaluates the new value, drops the old value, and then commits the new value; the source of the committed value becomes invalid. A source object or field cannot be moved, dropped, or replaced while a Borrow of it is active.

A function returns at most one value. When the result is Owned, the return slot receives ownership before the function drops its remaining Owned locals. When the result contains a Borrow, the return slot also transfers its dependency set; every source in that set must remain valid for the complete use interval of the returned value. A Borrow returned from a local Owner or temporary that is cleaned during the return is invalid. `Option[T]` represents presence or absence. `Result[T, E]` represents success or failure. An operation with no success payload returns `Result[(), E]`. `E` is an ordinary type and may be Copy or Owned. The language has no built-in `error` type.

`Option[T]` has variants `None` and `Some(T)`. `Result[T, E]` has variants `Ok(T)` and `Err(E)`. Constructing a variant copies a Copy payload and moves an Owned payload into the variant. Dropping an Owned variant drops only the Owned payload of the active variant. `None` has no payload. Variant assignment, argument passing, returning, and field storage follow the Copy/Owned classification. An inactive payload is never read.

`switch` moves an Owned variant and copies a Copy variant. Each case binds only the payload of the active variant. An Owned payload moves to the case binding and is dropped in that case scope if it remains there. Consuming an Owned variant invalidates the source location.

## 3. Borrow and Raw Pointers

`&T` is a shared read-only Borrow. `&mut T` is an exclusive mutable Borrow. `&x` and `&mut x` create these two Borrow kinds; `&` does not produce a raw pointer. Multiple shared Borrows may coexist. A mutable Borrow cannot overlap another Borrow or direct access to the same object. `&T` is Copy. `&mut T` is not Copy; transferring it invalidates the source Borrow.

Every Borrow carries a dependency set containing its source Owner or source Borrow. A Borrow remains valid from creation through the end of its dependent value's use, and every source in its dependency set remains valid throughout that interval. A Borrow may be stored in a local, function parameter, structure field, enum payload, generic instantiation, or return value. Storing or returning a Borrow transfers its dependency set with it. A Borrow-bearing value may be passed through a call only when the callee's dependency contract preserves every source required by the value. The compiler infers dependency sets from these transfer paths. When a dependency cannot be traced, the Borrow operation is rejected; the program uses an Owned transfer or a raw pointer for manual management. A dependency that would outlive its source, or whose transfer and destruction order cannot be proven, is a compile-time error.

The compiler ends a local Borrow binding at the last reachable use or transfer of that binding. A local binding declared in a nested block ends before control continues in the enclosing block; a Borrow transferred to a field, variant, return slot, or call result remains active through the destination's use interval. A source Owner remains protected while any dependent Borrow value remains usable. Distinct structure-field projections are independent Borrow locations; an operation on the complete object conflicts with every field projection. Enum payloads are treated as overlapping projections because their physical representation and active variant are unified by the type layout.

`*T` is a non-owning, Copy raw pointer. `addr(x)` takes the address of a Heap structure held by an Owner local or Owned parameter and returns `*T`. Moving the Owner does not change the address. A raw pointer may be passed or returned, but it does not extend target validity. Raw-pointer access to a Copy field uses `(*p).field`. A raw pointer cannot move, drop, or replace an entire object. The program is responsible for the address, alignment, target-validity, and access-conflict conditions of a dereference. Ryo has no `unsafe` block.

Borrow dependency, Owned, Move, Drop, and type checks are enabled in every compiler mode. `&mut T` always denotes an exclusive mutable Borrow of the same object; overlap with a shared Borrow, another mutable Borrow, or direct access is a compile-time error. `-check-unsafe` only adds static proof obligations for raw-pointer address, alignment, target validity, and access conflicts. Failure to prove a raw-pointer operation safe is a compile-time error in that mode. The option never disables or weakens any Borrow dependency, Owned, Move, Drop, or type check.

## 4. Drop and Exit

An Owned local is dropped when its scope exits, in reverse initialization order. A function return evaluates and transfers the result first, then drops remaining Owned locals from inner scopes outward. A moved location is not dropped. `drop(x)` explicitly destroys an Owner; using `x` afterward is a compile-time error.

Each structure type may define one `Drop` method. Destruction invokes the method first, then destroys still-owned Owned fields in reverse declaration order, and finally releases the object storage. `Drop` receives `&mut T`, cannot move or drop fields, cannot allocate, block, panic, or start an asynchronous task, and does not return an error. The compiler checks the transitive call graph of `Drop` under the same restrictions.

The continuing paths of `if/else`, `while`, and variant `switch` must have identical outer Owner initialization states at their merge points. Each `while` iteration drops loop-local Owners and Borrows before the back edge. `continue` evaluates the condition again; `break` exits the loop. No Borrow may survive a back edge. A Borrow that ends before the iteration ends is valid. Inconsistent Owner states at a loop back edge or exit point are compile-time errors. Early `return` performs its own cleanup. Abort-mode panic terminates the process immediately without pending Drop. Unwind-mode panic follows the MIR unwind cleanup model and has no LLVM output contract. Allocation failure and runtime-fatal errors terminate without cleanup.

## 5. Required Behavior

- Use-after-move after assignment, argument passing, returning, or field construction is rejected.
- Borrow conflicts, invalid Borrow dependencies, premature source destruction, and field replacement during a Borrow are rejected.
- Borrow dependencies are inferred through assignments, field and variant storage, generic instantiation, calls, returns, and control-flow merges. An untraceable dependency is rejected and requires an Owned transfer or a raw pointer.
- Last-use analysis ends a Borrow as soon as no reachable path can use or transfer it.
- Disjoint structure fields may be Borrowed independently; whole-object operations still require all field Borrows to have ended.
- Early return, nested scopes, explicit Drop, and automatic Drop destroy each resource at most once.
- A `while` condition is evaluated before every iteration; normal back edges and `continue` clean loop-local values, while `break` cleans loop-local values before exit.
- Inconsistent Owner states at a loop back edge or exit point are rejected.
- Owned `Some`, `Ok`, and `Err` payloads are transferred or destroyed exactly once during construction, destructuring, and scope exit.
- User `Drop` runs before Owned-field Drop; fields are destroyed in reverse declaration order.
- Copying a raw pointer does not create an Owner; `-check-unsafe` rejects a dereference it cannot prove valid.
- `T{...}` uses the current stack or temporary destination.
- `new(T{...})` uses the runtime Heap allocation and destruction path.
