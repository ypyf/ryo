# Ryo Interfaces

This document defines interface declarations, interface instances, method sets,
interface embedding, and static interface constraints. Interfaces are
compile-time constraints; an interface name is not a value type. Direct function
parameter annotations may use interfaces as anonymous generic constraints; see
[Generic Parameters](semantic.md#generic-parameters).

## 1. Interface Declarations

Interface declaration grammar is defined in [Syntax](syntax.md).

An interface contains directly declared method specifications and embedded
interface names. Embedded interfaces are prerequisite constraints on the same
target type. An interface declaration may have type, integer, and Boolean
parameters, which may occur in its signatures and prerequisite arguments.
Parameter constraints follow [Type System Specification](semantic.md).
An interface contains no fields or method bodies.

Each directly declared method name must be unique within its interface. Methods
belonging to different interfaces retain distinct owners, including when their
names and signatures coincide. Parameter names do not participate in signature
matching. Variadic status and element types do participate: `...T` and `[]T`
have different signatures. Interface methods may declare generic parameters independently of their interface
parameters;
a variadic parameter must be last. See [Generic Parameters](semantic.md#generic-parameters).

An interface may have no directly declared methods. Its instance body is then
empty, while its prerequisite instances remain required. An interface with no
methods or prerequisites is a marker constraint and still requires an explicit
instance. Embedding cycles are compile-time errors, including cycles through
aliases or through different instantiations of the same interface declaration.

An interface method may declare a `uses` bound. The bound is the complete set
of algebraic effects that a call through a symbolic interface constraint may
expose. An omitted `uses` clause is the empty set because the method has no
body from which to infer effects. An implementation may infer its effect bound
from its body; the inferred or explicitly declared bound must be a subset of
the interface method's bound. These bounds describe algebraic effects and do
not specify native output, mutation, or other observable behavior. See
[Effect System](effect-system.md) for bound semantics.
Variadic argument packing and its lifetime are defined in
[Generic Parameters](semantic.md#generic-parameters).

In an interface, `Self` denotes the implementing type. A first parameter may
use these receiver shorthands:

| Shorthand | Explicit parameter |
| --- | --- |
| `self` | `self Self` |
| `*self` | `self *Self` |
| `*const self` | `self *const Self` |

Each expands to an ordinary explicit parameter and participates in exact
signature matching, including pointer qualification. The lowercase `self`
remains an ordinary identifier elsewhere. `Self` may occur in any type
position, including later parameters and the result; it does not make the
interface generic.

```ryo
type Readable interface {
    read(*const self) i32;
}
type Cell struct { value: i32 }
instance Readable for Cell {
    func read(self: *const Self) i32 { return self.value; }
}
func read[T: Readable](value: *const T) i32 {
    return value.read();
}
```

The declaration `read(*const self)` is equivalent to
`read(self *const Self)`. Its implementation must accept `*const Cell`;
`*Cell` does not match. Calls may supply `*Cell` by qualification weakening,
`*const Cell` directly, or an addressable `Cell` through ordinary receiver
adaptation. These conversions do not change signature matching.

### Generic Interface Methods

A method's generic parameter list is independent of the enclosing interface's
parameter list. Its type, integer-constant, and Boolean-constant parameters are
in scope throughout that method's constraints, parameter types, and result
type. Interface-instance implementations declare the corresponding method
parameters explicitly or use anonymous parameter constraints. For signature
matching, anonymous parameters follow the explicitly declared parameters in
parameter order. The resulting implementation and interface lists must have
the same length and parameter kinds. Their names may
differ; constraints and signatures must agree after positional alpha-renaming,
interface-argument substitution, and binding `Self` to the instance target.

A method call may provide the complete ordered method argument list after the
method name. Without an explicit list, the checker infers method arguments from
the substituted parameter types and expected result under ordinary generic-call
inference. Every inferred argument must be uniquely determined and satisfy its
declared constraint. A constraint validates an argument; it does not by itself
choose an otherwise undetermined argument. Partial explicit method argument
lists are not defined.

For a call through a symbolic interface constraint, the call requirement
retains the selected interface method, its method arguments, and the signature
after method-argument substitution. Concrete specialization resolves that
requirement to the unique explicit interface instance and applies both the
instance arguments and method arguments to its implementation.

```ryo
type Readable interface {
    Read(self) []const u8;
    ReadPtr(*self) []const u8;
}

type Writable interface {
    Write(*self, value: []const u8);
}

type Formattable interface {
    Format(self, parts: ...[]const u8) []const u8;
}

type Equal[Rhs] interface {
    Equal(self, other: Rhs) bool;
}

type Equality[T] = Equal[T];

type Next interface {
    Next(self) Self;
}

type ReadWrite interface {
    Readable;
    Writable;
}

type ExplicitReadable[T] interface {
    Read(value: *T) []const u8;
}

func equal[T: Equal[T]](left: T, right: T) bool {
    return left.Equal(right);
}

func equal_alias[T: Equality[T]](left: T, right: T) bool {
    return left.Equal(right);
}
```

An interface declaration introduces a named interface constraint. Its identity is determined by its declaration and, for a parameterized interface, its ordered generic arguments. A parameter may be a type parameter, an integer or Boolean constant parameter, or a fixed byte-array constant parameter according to its constraint. Every use of a parameterized interface supplies exactly one generic argument for each declared parameter; an interface name or constraint alias is not an argument. Each argument must have the corresponding kind, and type and value arguments are checked by the rules in [Type System Specification](semantic.md). All arguments are substituted before any parameter constraint is checked. Substitution determines the directly declared signatures and prerequisite interfaces before instance validation.

When checking a type `T`, bind the interface's `Self` to `T` throughout each
method signature. Thus `Read(self) []const u8` requires `Read(value T) []const u8`.
Likewise, `ReadPtr(*self) []const u8` requires `ReadPtr(value *T) []const u8`.
An embedded interface binds its own `Self` to the same `T`, including when the
embedding interface is parameterized. `Self` never denotes the interface
declaration and does not create a separate type identity.

Effect operations use ordinary explicitly typed parameters; the interface-only
`self` forms do not apply to them. Their handler matching rules are defined in
[Effect System](effect-system.md).

All type parameter names in an interface, function, or parameterized alias are bound before their constraints are resolved. A constraint may refer to any parameter in the same list, including itself, as in `T: Equal[T]`. Constraints may combine interfaces with `+`, as in `T: Hash + Equal[T]`. A composition requires each constituent interface instance independently and introduces no new interface identity. Repeated constituents are checked once after alias expansion; constituents with different generic arguments remain distinct. The order of constituents does not affect satisfaction. Method lookup considers methods from every constituent and reports ambiguity when distinct interface owners provide the same unqualified method name.

Constraint aliases may name a composition and may be composed with other interface constraints, as in `type Key[T] = Hash + Equal[T];`. Alias expansion is transitive. A composition is valid only in a constraint position, including generic bounds, direct function-parameter annotations, and initialized local `var` or `let` annotations. The latter annotations retain the inferred concrete type and require every constituent interface to be satisfied. A composition cannot be used as an instance target or as a stored value type, field type, result type, or type argument. Composition cycles and non-interface constituents are compile-time errors.

Constraint checking records each active `(type, constraint)` obligation. Re-encountering the same active obligation does not recursively expand it; the required explicit interface instance is still checked. A distinct unresolved constraint cycle is a compile-time error.

F-bounded constraints are permitted. A self-reference such as `T: Equal[T]` is valid because `Equal` has no parameter constraint that recursively requires `T: Equal[T]`. The compiler resolves constraints with a finite obligation worklist:

1. Normalize aliases and resolve the interface name and all type arguments.
2. Check that the number of arguments matches the declared parameter count and that each argument has the declared type, integer-constant, or Boolean-constant kind.
3. Substitute the complete type-argument list by position, then enqueue each instantiated parameter constraint as an obligation.
4. Substitute each embedded interface and enqueue its explicit instance requirement for the same target type.
5. Resolve the unique instance for each required interface and validate its
   directly declared methods. Repeated paths to the same canonical interface
   and target pair reuse that instance.

Each obligation is identified by its resolved value type and instantiated constraint. An obligation already being processed is not expanded a second time. A completed obligation reuses the selected explicit interface instance and its normalized method set. If processing reaches a non-repeating unresolved obligation, or the required instance is absent, incomplete, or has a method with a different signature, validation fails. An interface declaration is invalid when its parameter-constraint expansion forms a cycle in which every participating constraint refers only to other members of the same cycle and the cycle contributes no method requirements:

```ryo
type A[T: B[T]] interface {}
type B[T: A[T]] interface {}
// Invalid: every participating constraint is in the same cycle, and it
// contributes no method requirement.

type C[T: D[T]] interface { Foo(self: T); }
type D[T: C[T]] interface { Bar(self: T); }
// Valid: the cycle contributes the Foo and Bar method requirements.
```

A symbolic type parameter's declared bound supplies an interface-instance
requirement in every declaration context, including named types and
interfaces. Embedded interfaces and substituted parameter constraints on that
same type supply their own instance requirements transitively. Each method retains the
interface that directly declares it as its owner. In the example above,
`C`'s parameter `T` requires the corresponding explicit instances for `Foo`
and `Bar`. For a concrete argument, substitution selects each unique instance
and validates its methods; revisiting a recursive obligation preserves those
requirements.

## 2. Method Owners and Interface Instances

Ryo has two method owner forms. A **Type-owned method** uses a resolved named
type declaration as its owner:

```ryo
type Box struct {
    value: i32,

    func read(self: *Self) i32 { return self.value; }
}
```

An **Interface-instance method** uses a resolved interface declaration and a
resolved target type as one owner:

```ryo
type Hashable interface {
    pub hash(self) u64;
}

instance Hashable for i32 {
    func hash(self: i32) u64 { return u64(self); }
}
```

The owner identity of an Interface-instance method is the pair
`(interface declaration, target type)`, including the complete generic
arguments of both declarations. The method belongs to that interface instance
and does not enter the target type's Type-owned method set.

An interface method is private to the defining module unless marked `pub`.
An interface with private methods can only be implemented for target types
declared in that module. Instance declarations inherit visibility from the
interface and target type.

The enclosing structure, enum, or newtype declaration owns each Type-owned
method. A method is private to the module by default, even when its owner
is public. An interface declaration or an alias does not create a
Type-owned method set. A new type has its own Type-owned method set and does not
inherit methods from its field types. A pointer type does not create a
method owner or a separate method set.

An `instance I for T { ... }` declaration establishes the explicit instance
`I(T)`. The target may be a named value type, pointer, slice, fixed-size array,
or tuple (including `()`). Aliases use the canonical target. Its methods have that instance as
their sole owner. The interface definition module or the named target type's
definition module may declare the instance. An unnamed target has no definition
module: only the interface definition module may declare its instances.
A named element or pointee does not authorize an instance for its containing
array, slice, pointer, or tuple. The block contains exactly one implementation for each method
directly declared by its interface. Prerequisite methods are implemented in their own
instances. An interface with no directly declared methods uses an empty block.

The pair `(interface declaration, target type)`, including all canonical generic
arguments, identifies one instance in a compilation. Two declarations whose
instance pairs can coincide are a compile-time error, including declarations
in different authorized modules. An alias uses its target's identity for
instance lookup and authorization. Each method name occurs at most once within
an owner. Distinct owners may define methods with the same name.

A generic target such as `Box[T]` binds unresolved bare argument names to the
corresponding target declaration parameters, with their kinds and constraints.
Those parameters are in scope throughout the instance header and method bodies.
A resolved argument such as `i32` denotes that concrete type. For example,
`instance I for Box[T] { ... }` covers the valid instantiations of `Box`, while
`instance I for Box[i32] { ... }` covers one instantiation. These declarations
overlap and cannot coexist. Coherence compares the resolved interface and target
patterns together: if a single substitution can make both pairs identical, the
declarations overlap. Generic constraints restrict which substitutions are
valid, but they do not establish disjointness between otherwise overlapping
patterns. The compiler does not use the currently declared set of implementations
to prove that two patterns' constraints cannot both hold.
This is a conservative rule: the compiler may reject declarations whose
constraints in fact have no common satisfying instantiation, because it does not
prove constraint disjointness during coherence checking.

A final instance type pack must expand at the end of the target tuple.
The fixed prefix matches first, then the pack binds the remaining types in
order. The interface module may therefore define one instance for all arities.

```ryo
instance[...T: Eq[T]] Eq[Self] for (...T) {
    func eq(self: Self, other: Self) bool {
        ...self |index, item| {
            if item != other[index] { return false; }
        }
        return true;
    }
}
```

The empty pack satisfies every element constraint vacuously. This instance
overlaps a separate `Eq[Self] for ()`. A fixed tuple target determines the
arity when checking overlap with a pack. For two open targets, the shared
fixed prefix and interface arguments must establish disjointness. Nested
tuples follow the same rule. Unknown tails are treated conservatively, so
relationships between repeated tails alone cannot establish disjointness.

For example, `instance[T: Hash] Marker for Array[T]` overlaps
`instance Marker for Array[User]` when `User` satisfies `Hash`; both select the
same `Marker(Array[User])` instance. The declarations are rejected as a pair,
even when their method bodies are never called.

An explicit parameter list after `instance` binds type and constant parameters
using the ordinary generic parameter rules:

```ryo
instance[T: Eq[T], N: usize] Eq[[N]T] for [N]T {
    func eq(self: Self, other: Self) bool {
        index := usize(0);
        while index < N {
            if self[index] != other[index] { return false; }
            index += 1;
        }
        return true;
    }
}
```

This example belongs in the module defining `Eq`. Each explicitly declared
parameter must occur in the interface or target pattern so instance matching
can determine it. Explicit parameter lists do not additionally infer parameters
from a named target. Their constraints are checked after instance substitution
and do not make overlapping patterns disjoint. `Self` denotes the entire target,
including its pointer or slice qualification. It is also available in the
header's interface arguments: `instance Eq[Self] for T` is equivalent to
`instance Eq[T] for T`.

Inside `type Box[T] struct { ... }`, a method can declare
`func get(self: Self) T { return self.value; }`. The owner's type and constant
parameters are in scope throughout the signature and body.
A call to `Box[i64].get(...)` substitutes `i64` for `T`, while a value
call obtains the same substitution from the base type. Concrete owner
arguments must satisfy the owner's constraints and constant-parameter
requirements.

The owner arguments may be omitted from a type-qualified call when the method
arguments or expected result uniquely determine them. The checker solves these
owner arguments together with the method's own generic arguments.
[Generic argument inference](semantic.md#generic-argument-inference) defines
the current-owner context and the requirements for a unique solution.

Method implementations use ordinary explicit parameters in both owner forms.
The `self` name has no implicit type. For example, an implementation for
`Hashable(i32)` writes `self i32` or `self *i32` as required by the interface
method signature. In an implementation, `Self` denotes the resolved owner
type: the Type-owned type in a Type-owned method and the target type in an
Interface-instance method. The `self`, `*self`, and `*const self` shorthands belong only to
interface method specifications.

## 3. Explicit Interface Satisfaction

A type satisfies an interface only through an explicit interface instance.
For `T` and `I`, the required evidence is the unique instance `I(T)`. Ordinary
Type-owned methods alone do not establish interface satisfaction.

After substitution, each instance method must have the declared method name,
explicit parameter list, result type, and variadic status. Its exposed `uses`
bound must be a subset of the interface method's bound. Parameter names do not
participate. Every parameter, including the first, participates in matching.
An interface implementation is invalid when a required method is missing, a
method has a different signature, or an extra method is declared for the
instance. A value parameter `self` does not match a pointer parameter `*T`, and
`*self` does not match a value parameter `T`.

### Prerequisite Interfaces

If `ReadWrite` embeds `Readable`, a valid `ReadWrite(T)` instance requires a
unique, separately declared `Readable(T)` instance. This requirement applies
even when the instance is unused or the prerequisite interface has no methods.
Declarations may occur in any source order within the compilation's module
closure. Declaring an instance creates only its own interface-and-target pair.

```ryo
type Readable interface { read(self) i32; }
type ReadWrite interface { Readable; write(*self, value: i32); }
type Buffer struct { value: i32 }

instance Readable for Buffer {
    func read(self: Self) i32 { return self.value; }
}
instance ReadWrite for Buffer {
    func write(self: *Self, value: i32) { self.value = value; }
}

func read[T: Readable](value: T) i32 { return value.read(); }
func inspect[T: ReadWrite](value: T) i32 { return read(value); }
```

A bound `T: ReadWrite` entails `T: Readable`. This implication permits generic
calls and method lookup using the prerequisite evidence. It introduces no
runtime interface representation or value conversion. A method obtained through
this implication belongs to `Readable(T)`; its explicit call is
`Readable(T).read(value)`. `ReadWrite(T)` owns only its directly declared methods.

For parameterized interfaces, substitute all type and constant arguments and
bind `Self` to the target before following a prerequisite. A generic instance
must establish prerequisite evidence for every target instantiation permitted
by its parameters and bounds. A prerequisite instance covering only one
specialization is insufficient for an unrestricted generic instance.

Prerequisites propagate transitively. Repeated and diamond paths to the same
canonical `(interface, target)` pair provide one piece of evidence and one
method owner. Different interface instantiations remain distinct owners.
Two different interfaces may directly declare the same method name, with equal
or different signatures; lookup diagnoses ambiguity when both owners are
candidates. A containing interface may also declare that name under its own
owner, subject to the same lookup rule.

Interface parameter constraints independently require their specified
instances. Recursive parameter-constraint validation follows Section 1;
embedding itself must form an acyclic graph of interface declarations.

## 4. Method Lookup and Calls

`Owner.method(args)` explicitly selects the method owner. `value.method(args)`
is the same call with an owner inferred from the receiver. The checker gathers
all matching Type-owned methods and available Interface-instance methods. All
owners have equal priority.

For an interface `I`, `I.method(args)` infers the instance target `T` from
the type of the first argument after argument expansion. The call then follows
the rules for `I(T).method(args)`, including ordinary argument and constraint
checking. The first argument is passed once. If no argument is supplied or its
type cannot be inferred, use the explicit instance form.

The implicit owner call has three outcomes:

1. One matching owner selects that method.
2. Multiple matching owners produce an ambiguity error.
3. No matching owner produces a missing-method error.

For example, if `i32.hash`, `Hashable(i32).hash`, and
`Identifiable(i32).hash` all match, `value.hash()` is ambiguous. These calls
select each owner explicitly:

```ryo
i32.hash(value);
Hashable(i32).hash(value);
Identifiable(i32).hash(value);
```

The selected method then uses the ordinary argument rules. `value.method(args)`
supplies `value` as the first argument. For a `*T` receiver, an addressable
writable `T` supplies `&value`. Value temporaries, including function results
and aggregate literals, are materialized for the duration of the call and
supply their address as well. For a `*const T` receiver, either a writable or
read-only addressable `T` supplies its address, qualified as required. An
explicit `*T` argument may also qualify to `*const T`. These are argument
conversions, not a change to the implementation owner or its method set. A
pointer base is not implicitly dereferenced for a value parameter. The base
expression is evaluated once before the remaining arguments in source order.
An explicit `&T{}` remains useful when a pointer value is needed independently
of a method call.

Receiver passing follows the same rules for method calls and effect handlers:

| Receiver type | `T` variable | `T` temporary |
| --- | --- | --- |
| `Self` | Pass the value | Pass the value |
| `*Self` | Implicitly take the address | Materialize storage and take its address |
| `*const Self` | Implicitly take the address | Materialize storage and take its address |

A read-only `T` location cannot supply a writable `*Self` receiver. It can
supply `*const Self`. Temporary storage remains valid for the containing call
or handled expression. Passing an existing pointer follows ordinary pointer
argument conversion rules and does not implicitly dereference it for a value
receiver.

Method visibility follows the visibility rules for named members. A private
Type-owned method is available only within its declaring module. An
Interface-instance method is available where both its interface instance and
method declaration are visible. Available interface evidence also supplies its
transitive prerequisite owners; repeated paths introduce no duplicate
candidates. Method privacy continues to apply in the declaring module.

## 5. Static Interface Constraints

An interface type in a generic constraint requires explicit interface-instance
evidence. A type parameter written as `T: I` requires the concrete argument to
have the unique instance `I(T)`. A parameterized constraint is written as
`T: I[A, B]`; its interface arguments are resolved and checked before the
instance is selected. When an argument is another type parameter, enclosing
substitutions apply first and the resulting interface instance requirement is
propagated with that parameter. Instantiating `I[A, B]` checks all interface
parameter constraints after substituting the complete argument list.

Generic calls through a type parameter use the method implementations recorded
by its explicit interface-instance evidence. When a concrete MIR instance is
collected, the compiler substitutes the canonical arguments and materializes
the selected Interface-instance method. The generated code contains no
interface value, method table, or runtime interface lookup.

## 6. Standard Equality Protocol

The generic `std/ops.Eq[Rhs]` interface participates in `==` and `!=`
selection as specified in [Equality Protocol](equality.md). Its instances
follow the same explicit implementation, visibility, and static specialization rules as other
interfaces. Operator use selects this interface owner directly rather than
performing ordinary unqualified method lookup.

## 7. Required Properties

Calls through a type parameter use only the Interface-instance requirements
supplied by its checked constraints. Each concrete instantiation uses the
implementation established by the selected explicit instance, with the same
argument and effect rules.
Generic requirements remain symbolic through generic MIR and are discharged
during concrete preparation; see
[Storage and Generic Analysis](compiler-design.md#storage-and-generic-analysis).

- Interface satisfaction is explicit and is determined by unique interface instances.
- Interface embedding entails explicit prerequisite instances and preserves original method owners.
- Static interface constraints are compile-time facts and leave no runtime
  interface artifact after concrete MIR instantiation.
- Generic interface calls use the statically selected method for each concrete
  MIR instance.
- Interface names may appear in constraints, direct function parameter annotations,
  embeddings, aliases, instance
  declarations, and explicit instance-owner selectors. They are not value types.
- Parameterized interfaces are instantiated before their explicit instance is validated.
- Parameterized interface names and parameterized constraint aliases are not value types or type arguments.
- F-bounded constraints use the same finite obligation algorithm as all other interface constraints.
- Selector-call syntax may take the address of a location or materialize a
  value temporary when the first explicit parameter is a pointer to that
  expression's type.
