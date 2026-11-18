# Ryo No-GC Memory Model

This document defines Ryo ownership, Borrow, destruction order, and raw-pointer
memory behavior.

## 1. Storage Boundary

Structure fields may contain Copy values, Owned values, or Borrow values, and
every field must be initialized. A recursively owned structure definition is a
compile-time error. Partial moves are not supported.

## 2. Values and Ownership

Copy values transfer by duplication; non-Copy values transfer by Move. Scalar
types and raw pointers are Copy, while `Vec[T]` is Move-only. A user-defined
structure, enum, or new type is Copy only with an explicit marker and Copy
stored values, as defined in [Interfaces](interfaces.md). A non-Copy structure
type `T` is Owned and represents the unique responsibility for destroying its
object. Moving an Owner between variables, parameters, return slots,
structure fields, and variant payloads transfers ownership and immediately
invalidates the source location. Copying a raw pointer copies only its address.
Borrow never transfers ownership. The storage and lifetime rules for `string`
and `Vec[T]` are defined in [String and Byte Storage](string-and-byte-storage.md).

`T{...}` constructs `T` in the current stack or temporary destination and returns an Owned `T`. `new(T{...})` returns an Owned `T` on the process Heap for types with nonzero storage. A zero-sized type has no storage allocation: its `new` result has a nonzero, correctly aligned address that may be shared with other zero-sized objects. The address is stable during the object's lifetime but is not an object-identity token. Allocation failure terminates the process immediately and runs no Drop. A successfully constructed object is destroyed by its Owned value; a zero-sized object still runs its `Drop` method, but has no storage release. Move does not change the object address. Allocation and release metadata are not part of the source-level object layout.

| Operation | Copy | Owned `T` | Borrow |
| --- | --- | --- | --- |
| Variable assignment | Copy | Move; source becomes invalid | `&T` copies; `&mut T` transfers the Borrow and invalidates the source Borrow |
| Function argument | Copy | Move to the parameter | Shared for `&T`; exclusive reborrow for `&mut T` |
| Function return | Copy | Move to the caller | Transfer the Borrow and its dependency set to the caller |
| Structure-field construction | Copy | Move into the field | Store the Borrow and its dependency set in the field |
| `drop(x)` | No operation | Destroy the object; `x` becomes invalid | End the Borrow only after no dependent value remains live |

Reading, Borrowing, or dropping a moved source is a compile-time error. A moved local variable may be assigned a new value; before that assignment the location is uninitialized, and after successful right-hand-side evaluation it becomes valid again. An entire structure may be moved. An Owned field cannot be moved out independently. An Owned field may only be Borrowed or replaced as a whole. Field assignment evaluates the new value, drops the old value, and then commits the new value; the source of the committed value becomes invalid. A source object or field cannot be moved, dropped, or replaced while a Borrow of it is active.

A function returns at most one value. When the result is Owned, the return slot receives ownership before the function drops its remaining Owned locals. When the result contains a Borrow, the return slot also transfers its dependency set; every source in that set must remain valid for the complete use interval of the returned value. A Borrow returned from a local Owner or temporary that is cleaned during the return is invalid.

Constructing an enum variant copies a Copy payload and moves an Owned payload
into the variant. Dropping an Owned enum drops only the Owned payload of its
active variant. Variant assignment, argument passing, returning, and field
storage follow the Copy/Owned classification. An inactive payload is never read.

`switch` moves an Owned variant and copies a Copy variant. Each case binds only the payload of the active variant. An Owned payload moves to the case binding and is dropped in that case scope if it remains there. Consuming an Owned variant invalidates the source location.

## 3. Borrow and Raw Pointers

`&T` is a shared read-only Borrow. `&mut T` is an exclusive mutable Borrow. `&x` and `&mut x` create these two Borrow kinds; `&` does not produce a raw pointer. Multiple shared Borrows may coexist. A mutable Borrow cannot overlap another Borrow or direct access to the same object. `&T` is Copy. `&mut T` is not Copy; transferring it invalidates the source Borrow.

Every Borrow carries a dependency set containing its source Owner or source Borrow. A Borrow remains valid from creation through the end of its dependent value's use, and every source in its dependency set remains valid throughout that interval. A Borrow may be stored in a local, function parameter, structure field, enum payload, generic type instantiation, or return value. Storing or returning a Borrow transfers its dependency set with it. A Borrow-bearing value may be passed through a call only when the callee's dependency contract preserves every source required by the value. The compiler infers dependency sets from these transfer paths. When a dependency cannot be traced, the Borrow operation is rejected; the program uses an Owned transfer or a raw pointer for manual management. A dependency that would outlive its source, or whose transfer and destruction order cannot be proven, is a compile-time error.

Function signatures declare borrowing with `&T` and `&mut T`; call sites pass the location directly, for example `read(item)` or `write(item)`. The compiler creates the corresponding temporary Borrow and checks its conflicts and dependency through the call.

The compiler ends a local Borrow binding at the last reachable use or transfer of that binding. A local binding declared in a nested block ends before control continues in the enclosing block; a Borrow transferred to a field, variant, return slot, or call result remains active through the destination's use interval. A source Owner remains protected while any dependent Borrow value remains usable. Distinct structure-field projections are independent Borrow locations; an operation on the complete object conflicts with every field projection. Enum payloads are treated as overlapping projections because their physical representation and active variant are unified by the type layout.

`*T` is a non-owning, Copy raw pointer. `addr(x)` takes the address of a Heap structure held by an Owner local or Owned parameter and returns `*T`. For a zero-sized `T`, the only address guarantees are that the pointer is nonzero and correctly aligned; two such objects may have the same address. Moving the Owner does not change the address. A raw pointer may be passed or returned, but it does not extend target validity. Raw-pointer access to a Copy field uses `(*p).field`. A raw pointer cannot move, drop, or replace an entire object. The program is responsible for the address, alignment, target-validity, and access-conflict conditions of a dereference. Ryo has no `unsafe` block.

Borrow dependency, Owned, Move, Drop, and type checks are enabled in every compiler mode. `&mut T` always denotes an exclusive mutable Borrow of the same object; overlap with a shared Borrow, another mutable Borrow, or direct access is a compile-time error. `-check-unsafe` only adds static proof obligations for raw-pointer address, alignment, target validity, and access conflicts. Failure to prove a raw-pointer operation safe is a compile-time error in that mode. The option never disables or weakens any Borrow dependency, Owned, Move, Drop, or type check.

## 4. Drop and Exit

An Owned local is dropped when its scope exits, in reverse initialization order. A function return evaluates and transfers the result first, then drops remaining Owned locals from inner scopes outward. A moved location is not dropped. `drop(x)` explicitly destroys an Owner; using `x` afterward is a compile-time error.

Each structure type may define one `Drop` method. Destruction invokes the method first, then destroys still-owned Owned fields in reverse declaration order, and finally releases nonzero object storage. `Drop` receives `&mut T`, cannot move or drop fields, cannot allocate, block, panic, or start an asynchronous task, and does not return an error. The compiler checks the transitive call graph of `Drop` under the same restrictions.

A new named structure type uses only its own user-defined `Drop`, if any. It
does not invoke the underlying type's user-defined `Drop`; its Owned fields
still receive the normal destruction sequence. An alias has its target's Drop
behavior.

The continuing paths of `if/else`, `while`, and variant `switch` must have identical outer Owner initialization states at their merge points. Each `while` iteration drops loop-local Owners and Borrows before the back edge. `continue` evaluates the condition again; `break` exits the loop. No Borrow may survive a back edge. A Borrow that ends before the iteration ends is valid. Inconsistent Owner states at a loop back edge or exit point are compile-time errors. Early `return` performs its own cleanup. Panic terminates immediately without pending Drop. Allocation failure and runtime-fatal errors terminate without cleanup.

## 5. Required Behavior

- Use-after-move after assignment, argument passing, returning, or field construction is rejected.
- Borrow conflicts, invalid Borrow dependencies, premature source destruction, and field replacement during a Borrow are rejected.
- Borrow dependencies are inferred through assignments, field and variant storage, generic type instantiation, calls, returns, and control-flow merges. An untraceable dependency is rejected and requires an Owned transfer or a raw pointer.
- Last-use analysis ends a Borrow as soon as no reachable path can use or transfer it.
- Disjoint structure fields may be Borrowed independently; whole-object operations still require all field Borrows to have ended.
- Early return, nested scopes, explicit Drop, and automatic Drop destroy each resource at most once.
- A `while` condition is evaluated before every iteration; normal back edges and `continue` clean loop-local values, while `break` cleans loop-local values before exit.
- Inconsistent Owner states at a loop back edge or exit point are rejected.
- Owned enum payloads are transferred or destroyed exactly once during construction, destructuring, and scope exit.
- User `Drop` runs before Owned-field Drop; fields are destroyed in reverse declaration order.
- Copying a raw pointer does not create an Owner; `-check-unsafe` rejects a dereference it cannot prove valid.
- `T{...}` uses the current stack or temporary destination.
- `new(T{...})` uses the runtime Heap allocation and destruction path for nonzero-sized types; a zero-sized result does not allocate or release storage.
