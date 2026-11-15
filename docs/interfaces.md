# Ryo Interfaces

This document defines interface declarations, method-set satisfaction, interface embedding, the `Copy` marker, and static interface constraints. Interfaces are compile-time constraints; an interface name is not a value type.

## 1. Interface Declarations

Interface declaration grammar is defined in [Syntax](syntax.md).

An interface contains method specifications and embedded interface names. It contains no fields and no method bodies. An interface declaration may declare type parameters; those parameters may occur in method parameter types, result types, and embedded-interface arguments. Each parameter may have an interface constraint. A constraint may refer to the parameter it constrains or to an earlier parameter in the same list. It may not refer to a later parameter. A method name occurs at most once in the complete method set. An embedded interface contributes all of its methods to the containing interface. Embedding an empty interface contributes no methods. `Copy` may be embedded; embedding it adds the compile-time `Copy` requirement and contributes no methods. An empty interface is valid and has an empty method set. Interface methods may declare one variadic parameter, but cannot declare type parameters. A variadic parameter must be the final parameter in its parameter list.

Two specifications with the same method name are one method when their parameter and result types are identical, including variadic status and the element type of a variadic parameter. Parameter names do not participate in method identity. A variadic parameter `...T` and a non-variadic parameter `[]T` are different parameter types and do not form the same signature. `[]T` is not a type expression in the current language. Specifications with the same name and different signatures make the interface declaration invalid. An embedding cycle is a compile-time error.

```ryo
type Readable interface {
    Read() string
}

type Writable interface {
    Write(value string) ()
}

type Formattable interface {
    Format(parts ...string) string
}

type Clone[T] interface {
    Clone() T
}

type CloneConstraint[T] = Clone[T]
// Normalize CloneConstraint[T] to Clone[T] before checking the obligation.

type Wrapper[T] interface {
    Clone[T]
    Get() T
}

func clone[T: Clone[T]](value T) T {
    return value.Clone()
}

func clone_alias[T: CloneConstraint[T]](value T) T {
    return value.Clone()
}

type ReadWrite interface {
    Readable
    Writable
}
```

An interface declaration introduces a named interface constraint. Its identity is determined by its declaration and, for a parameterized interface, its ordered type arguments. Every use of a parameterized interface supplies exactly one value type expression for each declared parameter; an interface name or constraint alias is not a type argument. Type arguments are substituted from left to right. Each argument is checked against its parameter's constraint after all earlier arguments have been substituted. The substituted arguments are then applied recursively to the interface method set and to every embedded interface before method satisfaction is checked.

A type parameter in an interface, function, or parameterized alias may refer to itself in a constraint, as in `T: Clone[T]`. Constraint checking records each active `(type, constraint)` obligation. Re-encountering the same active obligation does not recursively expand it; the instantiated interface's method set is still checked. A distinct unresolved constraint cycle is a compile-time error. An interface name is used as a compile-time constraint. An interface name may appear as an embedded interface name or as the target of a type alias. A type alias whose target is an interface declaration, an interface instantiation, or another constraint alias remains a constraint alias and cannot be used as a value type, field type, parameter type, result type, or type argument.

F-bounded constraints are permitted. A self-reference such as `T: Clone[T]` is valid because `Clone` has no parameter constraint that recursively requires `T: Clone[T]`. The compiler resolves constraints with a finite obligation worklist:

1. Normalize aliases and resolve the interface name and all type arguments.
2. Check that the number of arguments matches the declared parameter count, and require every argument to be a value type expression.
3. Substitute type arguments from left to right. For each interface parameter, enqueue an obligation for its substituted parameter constraint after all earlier arguments have been substituted.
4. Expand embedded interface instantiations recursively and enqueue their parameter constraints and method requirements.
5. Compare the method set of the type being checked with the resulting substituted method set.

Each obligation is identified by its resolved value type and instantiated constraint. An obligation already being processed is not expanded a second time. A completed obligation reuses both its successful satisfaction result and the normalized method set produced for that obligation. If processing reaches a non-repeating unresolved obligation, or a required method is absent or has a different signature, satisfaction fails. An interface declaration is invalid when its parameter-constraint expansion forms a cycle in which every participating constraint refers only to other members of the same cycle and the cycle contributes no method requirements:

```ryo
type A[T: B[T]] interface {}
type B[T: A[T]] interface {}
// Invalid: every participating constraint is in the same cycle, and it
// contributes no method requirement.

type C[T: D[T]] interface { Foo() }
type D[T: C[T]] interface { Bar() }
// Valid: the cycle contributes the Foo and Bar method requirements.
```

## 2. Method Satisfaction

Regular methods have a named receiver type declared in the same compilation
unit, or its `&T` or `&mut T` form. Borrow receivers require an underlying Heap
structure; value receivers are available for every named value type. An
omitted receiver variable name binds as `self`. Methods cannot declare type
parameters or overload another method of the same named type and name. An alias
cannot be a method receiver and has its target's methods; a new named type
inherits no methods. Raw
pointer types do not inherit their target's methods. Method lookup is separate
from free-function lookup: `read(x)` and `x.read()` resolve independently.

A type satisfies an interface when its method set contains every method in the instantiated interface method set with an identical name, parameter list, and result type. The type being checked may be a concrete type or an in-scope type parameter. Satisfaction is implicit; no implementation declaration is written at the use site. For example, `T` satisfies `Clone[T]` when its method set contains `Clone() T`; `Wrapper[T]` requires `Clone() T` and `Get() T` after recursive embedding substitution.

The receiver determines the method set that can satisfy an interface:

- `T` contains methods declared with a `T` value receiver.
- `&T` contains methods declared with an `&T` shared Borrow receiver, and value-receiver methods only when `T` satisfies `Copy`.
- `&mut T` contains methods declared with an `&T` shared Borrow receiver and an `&mut T` exclusive Borrow receiver, and value-receiver methods only when `T` satisfies `Copy`.

An interface method has no receiver in its declaration. A value-receiver method satisfies the method for `T`; it also satisfies the method for `&T` and `&mut T` only when `T` satisfies `Copy`, because a value receiver copies a Copy receiver and Moves a non-Copy Owned receiver. A shared Borrow receiver satisfies the method for `&T` and `&mut T`. An exclusive Borrow receiver satisfies the method only for `&mut T`. A Borrow cannot call a value receiver that requires moving a non-Copy Owned value.

When a method is called on a `&T` value, the selected receiver is `&T`. When it is called on a `&mut T` value, the selected receiver is `&T` through a shared reborrow or `&mut T` through an exclusive reborrow. A `Location`-category receiver with static type `T` may call an `&T` receiver; the compiler inserts a shared Borrow for the call. This is allowed because a shared Borrow only adds a read-only loan to already identified storage and cannot change the Owner's state or representation. A value whose static type is `T` cannot call an `&mut T` receiver without an explicit `&mut` expression. An exclusive Borrow changes the access permission to unique mutable access and can invalidate or conflict with existing loans, so its creation must be explicit. These adjustments preserve the source Borrow dependency and do not extend its valid interval.

Borrow receivers do not consume their Owner. Method receivers are evaluated
before explicit arguments, which are then evaluated in source order.

Method visibility is resolved in the file containing the call or constraint check. A private method participates in satisfaction only when the operation that requires satisfaction is in the same file as the private method's declaration. An interface declaration may not contain a method named `Drop`; such a declaration is a compile-time error. For a user-defined type, the compiler-recognized `func (T) Copy() {}` declaration establishes the `Copy` marker after the stored-value checks in Section 3.

## 3. The `Copy` Marker Interface

`Copy` is a predeclared marker interface with no method requirements. It is used in generic constraints and compile-time Copy classification.

The following types satisfy `Copy` intrinsically:

- all fixed-width integer primitives, `bool`, `string`, and `()`;
- raw pointers;
- shared Borrow values `&T`.

`&mut T` does not satisfy `Copy`. A user-defined structure, enum, or new named type satisfies `Copy` only when it declares the compiler-recognized marker method `func (T) Copy() {}`. The declaration is valid only when every stored value satisfies `Copy` and the type has no `Drop` method. A generic type parameter satisfies `Copy` only under a `T: Copy` constraint. The compiler checks the constraint after substitution. The marker method is not an ordinary interface method and is not callable.

## 4. Static Interface Constraints

An interface type in a generic constraint requires method-set satisfaction:

A type parameter written as `T: I` requires the argument type to satisfy interface `I`. A parameterized constraint is written as `T: I[A, B]`; its interface arguments are resolved and checked before satisfaction is tested. When an argument is another type parameter, the enclosing declaration's substitutions are applied first and that argument's own constraint must be satisfied at the declaration or use site where `I[A, B]` is instantiated. Instantiating `I[A, B]` also checks `A` and `B` against all constraints declared by `I`, after substituting earlier arguments. Interface satisfaction is checked while the generic declaration and its obligations are analyzed. When a concrete MIR instance is collected, the compiler substitutes the canonical type arguments and materializes the statically selected method call in that instance. The generated code contains no interface value, method table, or interface lookup for this call.

The compiler rejects a type argument whose method set does not satisfy the constraint. After substitution, the compiler checks the receiver rules in Section 2, including the `Copy` requirement for using a value-receiver method through `&T` or `&mut T`, together with the Borrow dependency and lifetime rules defined in [Ownership, Borrow, and Dependency Analysis](ownership-borrow-analysis.md). A constraint does not change the ownership or Borrow category of the substituted type.

## 5. Required Properties

- Interface satisfaction is implicit and is determined by method sets.
- Interface embedding is compile-time method-set inclusion.
- Static interface constraints are compile-time facts and leave no runtime
  interface artifact after concrete MIR instantiation.
- Generic interface calls use the statically selected method for each concrete
  MIR instance.
- `Copy` is a compile-time marker interface.
- Interface names are not value types and may appear only in constraint position, embedding position, or as a type-alias target.
- Parameterized interfaces are instantiated before method-set satisfaction is tested.
- Parameterized interface names and parameterized constraint aliases are not value types or type arguments.
- F-bounded constraints use the same finite obligation algorithm as all other interface constraints.
- Call resolution may insert a shared Borrow for an `&T` receiver on a `Location`-category value, but never inserts an exclusive Borrow for an `&mut T` receiver.
