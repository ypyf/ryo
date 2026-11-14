# Ryo Type Declarations and Method Sets

This document defines Ryo type declarations, type identity, method declarations, method sets, and access control. All types, fields, variants, functions, and methods are public by default. `private` is visible only within the file that declares the item; a private item cannot be referenced from another file in the same package.

## 1. The Two Type Declarations

`type New Existing` defines a new named type. `New` and `Existing` have different type identities, and every name in a declaration chain has its own identity. `New` uses the representation, fields or variant structure, Copy/Owned classification, and layout of `Existing`, but does not inherit its methods or user-defined `Drop`. Static type identity determines assignment, arguments, return values, variant payloads, and method lookup. Different identities are not implicitly convertible.

`type Alias = Existing` defines a type alias. `Alias` and `Existing` are the same type and have the same method set, Copy/Owned classification, layout, and Drop behavior. The compiler expands aliases during type resolution; an alias creates neither a new instantiation nor an independent LLVM type identity.

The right-hand side of either declaration is a fully instantiated type expression and may refer to a declaration that appears later in the file. An alias or new named type may name a Borrow type or a type containing Borrow values. A parameterized alias declares type parameters and substitutes them into its target on each use; it does not create a new type identity. Parameterized new named types are not defined. Borrow dependencies are checked at every construction, transfer, field assignment, call, return, and destruction. Type-alias cycles and representation cycles in new named types are compile-time errors.

```ryo
type Item struct { id int }
type SameItem = Item
type LoadResult = Result[Item, int]
type CloneAlias[T] = Clone[T]
```

`SameItem` and `Item` are the same type. `LoadResult` and `Result[Item, int]` are the same type. `CloneAlias[T]` is a parameterized constraint alias; `CloneAlias[Item]` is the same constraint as `Clone[Item]` and cannot be used as a value type or type argument. A Copy type whose final underlying scalar family is `int` or `bool` can be explicitly converted with `Target(value)`; other types have no conversion.

## 2. Method Declarations

A regular method is declared as `func (self ReceiverType) Name(parameters) ReturnType` or `private func (self ReceiverType) Name(parameters) ReturnType`. The receiver type is a named non-Borrow type declared in the same compilation unit, or its `&T` or `&mut T` form. The receiver variable name is optional; an omitted name binds as `self`. `&T` and `&mut T` receivers are restricted to types whose underlying representation is a Heap structure. A value receiver is available for every named value type. A value receiver copies a `Copy` receiver and Moves a non-Copy Owned receiver. A Borrow cannot call a value receiver that requires moving a non-Copy Owned value. Parameters and return values follow the ordinary function ownership rules. A parameter list may contain at most one variadic parameter, written `...T`, and that parameter must be last. Its variadic status and element type are part of the method signature; `...T` does not match a non-variadic `[]T` parameter. Methods do not support type parameters or overloading. Generic functions may declare type parameters with interface constraints; their interface calls are statically dispatched after monomorphization.

`Copy` is a predeclared marker interface used for compile-time Copy classification and type-parameter constraints. `int`, `bool`, `string`, `()`, raw pointers, and shared Borrow values satisfy it intrinsically; `&mut T` does not. A user-defined structure, enum, or new type satisfies it only when it declares `func (T) Copy() {}` and every stored value satisfies `Copy`; a type with `Drop` cannot satisfy it. The marker method is compiler-recognized, has an empty body, and is not an ordinary callable method. Aliases inherit the Copy semantics of their target. The complete interface rules are defined in [Interfaces](interfaces.md).

A parameter declared as `T: Copy` accepts only Copy type arguments. A parameterized enum is Copy for an instantiation only when it declares `func (T) Copy() {}` and every instantiated payload is Copy.

`Drop` is the special method of a structure type and has the fixed signature `func (self &mut T) Drop()`. Its body may read and write receiver Copy fields, use Copy locals, and call functions subject to the same restrictions. It cannot allocate, block, panic, start a task, Move an Owned value, or Drop an Owned value. A new named type whose underlying type is a structure may define its own `Drop`. An alias cannot be used as a method receiver and cannot define an independent `Drop`; it inherits the target type's methods and Drop. Source code cannot invoke `Drop` with method-call syntax.

```ryo
func (item &Item) ID() int {
    return item.id
}

func (item &mut Item) SetID(id int) {
    item.id = id
}

func (item Item) Consume() int {
    return item.id
}
```

## 3. Method Sets and Calls

The method set of `T` contains value-receiver methods declared for `T`. The method set of `&T` contains read-only Borrow-receiver methods. The method set of `&mut T` contains read-only and mutable Borrow-receiver methods. The compiler filters method sets by the file containing the call: the declaration file includes private methods, and other files include only public methods. An alias has the target type's method set. `*T` does not obtain methods from `T`; a new named raw-pointer type has only value-receiver methods declared directly on that type. A new named type does not inherit methods from its underlying named type. The implicit shared Borrow adjustment at a call site does not add `&T` methods to the method set of `T`.

`receiver.Name(args)` resolves the receiver's static type and then selects the unique method with that name. A value-receiver call Moves an Owner to the method parameter. A `Location`-category receiver whose static type is `T` may call an `&T` receiver; the compiler inserts a shared Borrow for the call. A receiver whose static type is `T` cannot call an `&mut T` receiver without an explicit mutable Borrow, such as `(&mut x).Name(args)`. The inserted or explicit Borrow lasts for the complete dependency interval required by the call result and arguments; when no result or stored value depends on it, it ends when the method returns. A value receiver on a Copy type copies the receiver. An Owned temporary may call a value receiver. An explicit `&T` value can call only read-only Borrow receivers. An explicit `&mut T` value can call read-only or mutable Borrow receivers; the original Borrow is suspended during the call and restored afterward. A read-only call through `&mut T` creates a read-only reborrow. An explicit Borrow or a result containing one may be stored or returned when its dependency set is preserved and proven valid.

An Owned field cannot be used as a value-receiver call target. A Borrow receiver on a field requires explicit `&x.field` or `&mut x.field`; the field Borrow continues to lock the root Owner. A Borrow-receiver method cannot transfer or destroy the borrowed object. A value-receiver call consumes the Owned object, and the caller no longer owns it. The receiver and explicit arguments are evaluated in source order. Evaluated but untransferred Owned values are cleaned up before control leaves the call expression.

Method lookup does not use the global function namespace: `read(x)` and `x.read()` are different declarations and calls. The compiler lowers a method call to an ordinary function call with an explicit receiver after completing Move/Borrow checking. Calls reachable only from `Drop` are subject to the transitive `Drop` effect check.

## 4. Required Behavior

- An alias preserves methods, Drop, and type identity; a new named type does not inherit methods or Drop.
- Different new named types cannot be assigned or passed directly to one another.
- A value receiver consumes an Owned structure or Owned variant; a Borrow receiver leaves the original Owner or Borrow usable after the call.
- `&T` cannot call a mutable method; a reborrow through `&mut T` ends at the call unless a returned or stored value carries its inferred dependency; a raw pointer cannot automatically call methods of its target type.
- Dropping a new named structure calls only that type's user-defined `Drop`; its Owned fields are still destroyed exactly once in reverse declaration order.
