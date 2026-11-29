# Ryo Interfaces

This document defines interface declarations, method-set satisfaction, interface embedding, and static interface constraints. Interfaces are compile-time constraints; an interface name is not a value type.

## 1. Interface Declarations

Interface declaration grammar is defined in [Syntax](syntax.md).

An interface contains method specifications and embedded interface names. It contains no fields and no method bodies. An interface declaration may declare type parameters and integer or Boolean constant parameters; those parameters may occur in method parameter types, result types, and embedded-interface arguments. A type parameter may have an interface constraint; a constant parameter's built-in type annotation fixes its value kind and range. A constraint may refer to any parameter in the same list, including itself or one declared later. A method name occurs at most once in the complete method set. An embedded interface contributes all of its methods to the containing interface. Embedding an empty interface contributes no methods. An empty interface is valid and has an empty method set. Interface methods may declare one variadic parameter, but cannot declare type parameters. A variadic parameter must be the final parameter in its parameter list.

Two specifications with the same method name are one method when their parameter and result types are identical, including variadic status and the element type of a variadic parameter. Parameter names do not participate in method identity. A variadic parameter `...T` and a non-variadic parameter `[]T` are different parameter types and do not form the same signature. Specifications with the same name and different signatures make the interface declaration invalid. An embedding cycle is a compile-time error. Slice type and parameter rules are defined in [Pointers and Slices](pointers-and-slices.md).

The current interface method grammar has no `uses` clause, so its required
exposed algebraic effect bound is empty. A method with a nonempty exposed
bound cannot satisfy that requirement. An empty bound does not require purity
or forbid native output or mutation; it has the meaning specified in
[Effect System](effect-system.md). This bound also applies when analyzing a
call through a symbolic interface requirement. Variadic argument packing and
its lifetime are defined in
[Variadic Parameters](pointers-and-slices.md#variadic-parameters).

In an interface, `Self` is bound exclusively to the type implementing that
interface. In an interface method specification, a bare first parameter `self`
has type `Self`, and `*self` has type `*Self`. Thus `Read(self) string` is
shorthand for `Read(self Self) string`, and `ReadPtr(*self) string` is shorthand
for `ReadPtr(self *Self) string`. Both are explicit parameters for the existing
complete signature-matching rules. The lowercase `self` remains an ordinary
identifier elsewhere, including in method definitions. `Self` may occur in any
type position within an interface method specification, including later
parameters and the result. These forms do not make the interface generic.
Explicitly typed parameters remain valid.

```ryo
type Readable interface {
    Read(self) string;
    ReadPtr(*self) string;
}

type Writable interface {
    Write(*self, value string) ();
}

type Formattable interface {
    Format(self, parts ...string) string;
}

type Equal[Other] interface {
    Equal(self, other Other) bool;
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
    Read(value *T) string;
}

func equal[T: Equal[T]](left T, right T) bool {
    return left.Equal(right);
}

func equal_alias[T: Equality[T]](left T, right T) bool {
    return left.Equal(right);
}
```

An interface declaration introduces a named interface constraint. Its identity is determined by its declaration and, for a parameterized interface, its ordered generic arguments. A parameter may be a type parameter, an integer constant parameter, or a Boolean constant parameter according to its constraint. Every use of a parameterized interface supplies exactly one generic argument for each declared parameter; an interface name or constraint alias is not an argument. Each argument must have the corresponding kind, and type, integer, and Boolean arguments are checked by the rules in [Type System Specification](semantic.md). All arguments are substituted before any parameter constraint is checked. The substituted arguments are then applied recursively to the interface method set and to every embedded interface before method satisfaction is checked.

When checking a type `T`, bind the interface's `Self` to `T` throughout each
method signature. Thus `Read(self) string` requires `Read(value T) string`.
Likewise, `ReadPtr(*self) string` requires `ReadPtr(value *T) string`.
An embedded interface binds its own `Self` to the same `T`, including when the
embedding interface is parameterized. `Self` never denotes the interface
declaration and does not create a separate type identity.

Effect operations use ordinary explicitly typed parameters; the interface-only
`self` forms do not apply to them. Their handler matching rules are defined in
[Effect System](effect-system.md).

All type parameter names in an interface, function, or parameterized alias are bound before their constraints are resolved. A constraint may refer to any parameter in the same list, including itself, as in `T: Equal[T]`. Constraint checking records each active `(type, constraint)` obligation. Re-encountering the same active obligation does not recursively expand it; the instantiated interface's method set is still checked. A distinct unresolved constraint cycle is a compile-time error. An interface name is used as a compile-time constraint. An interface name may appear as an embedded interface name or as the target of a type alias. A type alias whose target is an interface declaration, an interface instantiation, or another constraint alias remains a constraint alias and cannot be used as a value type, field type, parameter type, result type, or type argument.

F-bounded constraints are permitted. A self-reference such as `T: Equal[T]` is valid because `Equal` has no parameter constraint that recursively requires `T: Equal[T]`. The compiler resolves constraints with a finite obligation worklist:

1. Normalize aliases and resolve the interface name and all type arguments.
2. Check that the number of arguments matches the declared parameter count and that each argument has the declared type, integer-constant, or Boolean-constant kind.
3. Substitute the complete type-argument list by position, then enqueue each instantiated parameter constraint as an obligation.
4. Expand embedded interface instantiations recursively and enqueue their parameter constraints and method requirements.
5. Compare the method set of the type being checked with the resulting substituted method set.

Each obligation is identified by its resolved value type and instantiated constraint. An obligation already being processed is not expanded a second time. A completed obligation reuses both its successful satisfaction result and the normalized method set produced for that obligation. If processing reaches a non-repeating unresolved obligation, or a required method is absent or has a different signature, satisfaction fails. An interface declaration is invalid when its parameter-constraint expansion forms a cycle in which every participating constraint refers only to other members of the same cycle and the cycle contributes no method requirements:

```ryo
type A[T: B[T]] interface {}
type B[T: A[T]] interface {}
// Invalid: every participating constraint is in the same cycle, and it
// contributes no method requirement.

type C[T: D[T]] interface { Foo(self T); }
type D[T: C[T]] interface { Bar(self T); }
// Valid: the cycle contributes the Foo and Bar method requirements.
```

A symbolic type parameter's declared bound supplies method evidence in every
declaration context, including named types and interfaces. Embedded interfaces
and substituted parameter constraints on that same type contribute their
method requirements transitively. In the example above, `C`'s parameter `T`
has evidence for both `Foo` and `Bar`. For a concrete argument, every required
method must exist with the substituted signature; revisiting a recursive
obligation preserves those method requirements.

## 2. Method Satisfaction

Methods are declared as `func Type.method(...) { ... }`. A named type and its
methods may be declared in different source files of the same module. Those
declarations contribute to the same method set. Methods are ordinary functions
with explicit parameters; `self` is only a conventional parameter name.
Methods cannot declare their own type parameters or overload another method
with the same name for the same named type, including across files. An alias
cannot own a method declaration or create a separate method namespace.
Pointer types do not acquire their pointee type's method set. A method cannot
share a name with a field or enum variant of its owning type. Method lookup is
separate from free-function lookup.

For a parameterized owner `Box[T]`, a declaration such as
`func Box[U].get(self Box[U]) U` binds `U` to the owner's parameter by
position. This binding list has the same length and parameter kinds as the
owner's complete parameter list, including integer and Boolean constant
parameters. The method has no additional generic parameter list. A call to
`Box[i64].get(...)` substitutes `i64` for `U`; a value call obtains the same
substitution from the base type. The concrete owner arguments must satisfy the
owner's constraints and constant-parameter requirements.

Within an ordinary named type's method signature and body, `Self` is bound to
that method's owner type.
For `func Box[U].identity(value Self) Self`, it denotes `Box[U]`; in a concrete
`Box[i64]` call, it denotes `Box[i64]`. `Self` is a type keyword, not a value or
an implicit parameter. The method still declares every parameter explicitly,
and its parameter names have no special status. `Self` is unavailable in free
functions, effect operations, fields, and type declarations outside interface
method specifications.

A type satisfies an interface when its method set contains every method in the
instantiated interface method set with an identical name, explicit parameter
list, result type, and a compatible exposed effect bound. Parameter names do
not participate. Every parameter,
including the first, participates in matching. Satisfaction is implicit; no
implementation declaration is written at the use site. For example, `T`
satisfies `Equal[T]` when its method set contains `Equal(value T, other T) bool`.
Likewise, `T` satisfies `Next` when it has `Next(value T) T`. An explicitly
typed interface parameter such as `Equal(value T, other T) bool` is checked by
the same signature rules. A value parameter `self` does not match a pointer
parameter `*T`, and `*self` does not match a value parameter `T`.

`Type.method(args)` selects an associated method and checks its written
arguments without hidden adjustments. `value.method(args)` supplies `value`
as the first argument; when the first parameter is `*T` and `value` is an
addressable `T`, it supplies `&value` instead. A pointer base is not
implicitly dereferenced when the first parameter is a value type. Both forms
resolve to the same method and use its explicit-parameter signature. The base
expression is evaluated once before the remaining arguments, which are
evaluated in source order. The value form requires a first parameter. A pointer
value can use this call form when its type matches that parameter, even though
the pointer type does not thereby gain the pointee type's method set for
interface satisfaction. A structure literal is not an addressable base for
implicit address-taking: `T{}.method()` does not match a first parameter of
`*T`; `(&T{}).method()` passes the explicitly obtained pointer.

Method visibility follows the visibility rules for named type members. A
private method participates in satisfaction only within the module that
declares it.

## 3. Static Interface Constraints

An interface type in a generic constraint requires method-set satisfaction:

A type parameter written as `T: I` requires the argument type to satisfy interface `I`. A parameterized constraint is written as `T: I[A, B]`; its interface arguments are resolved and checked before satisfaction is tested. When an argument is another type parameter, the enclosing declaration's substitutions are applied first and that argument's own constraint must be satisfied at the declaration or use site where `I[A, B]` is instantiated. Instantiating `I[A, B]` also checks `A` and `B` against all constraints declared by `I`, after substituting the complete argument list. Interface satisfaction is checked while the generic declaration and its obligations are analyzed. When a concrete MIR instance is collected, the compiler substitutes the canonical type arguments and materializes the statically selected method call in that instance. The generated code contains no interface value, method table, or interface lookup for this call.

The compiler rejects a type argument whose method set does not satisfy the
constraint. After substitution, it compares every explicit parameter and
result type.

## 4. Required Properties

Calls through a type parameter use only the method requirements supplied by
its checked constraints. Each concrete instantiation uses the implementing
method established by satisfaction, with the same argument and effect rules.
The compiler's requirement, substitution, and call representations are defined in
[Compiler Design](compiler-design.md#expressions).

- Interface satisfaction is implicit and is determined by method sets.
- Interface embedding is compile-time method-set inclusion.
- Static interface constraints are compile-time facts and leave no runtime
  interface artifact after concrete MIR instantiation.
- Generic interface calls use the statically selected method for each concrete
  MIR instance.
- Interface names are not value types and may appear only in constraint position, embedding position, or as a type-alias target.
- Parameterized interfaces are instantiated before method-set satisfaction is tested.
- Parameterized interface names and parameterized constraint aliases are not value types or type arguments.
- F-bounded constraints use the same finite obligation algorithm as all other interface constraints.
- Selector-call syntax may take the address of an addressable base expression
  when the first explicit parameter is a pointer to that expression's type.
