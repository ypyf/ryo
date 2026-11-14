# Ryo Syntax

This document is the formal syntax definition of Ryo. It uses Extended Backus-Naur Form: `::=` defines a production, `|` separates alternatives, `[...]` denotes an optional item, `{...}` denotes zero or more repetitions, and `(...)` groups items. Whitespace may occur between tokens. Newline handling is defined by the semicolon-insertion rules below.

## 1. Compilation Units

A compilation unit contains all non-hidden `.ryo` files in one package directory. Every file begins with `package main`. The compilation unit contains exactly one `main` function with no parameters and no return value. Files do not use `import`; declarations in the compilation unit may refer to one another in any order.

```ebnf
source_file ::= "package" "main" statement_terminator { top_decl }
top_decl   ::= [ "private" ] ( type_decl | func_decl )
statement_terminator ::= ";"
```

`private` can modify a type, type alias, function, method, structure field, or variant. A declaration without `private` is public. A private declaration is visible in its declaring file and invisible in every other file.

## 2. Lexical Forms

```ebnf
identifier ::= letter { letter | digit | "_" }
letter     ::= "A".."Z" | "a".."z" | "_"
digit      ::= "0".."9"
int_lit    ::= digit { digit }
bool_lit   ::= "true" | "false"
unit_lit   ::= "(" ")"
string_lit ::= '"' { string_char | escape } '"'
string_char ::= any UTF-8 code point except '"', '\\', CR, and LF
escape     ::= "\\" ( "\\" | '"' | "n" | "r" | "t" | "0" )
```

Identifiers are case-sensitive. Integers use decimal notation. A positive integer literal is in the range `0` through `9223372036854775807`. String literals contain UTF-8 text and support `\\`, `\"`, `\n`, `\r`, `\t`, and `\0` escapes. Character and floating-point literals are not part of the language. Comments use `//` or `/* ... */`; block comments do not nest.

Reserved keywords are:

```text
package private type struct enum interface func if else while break continue switch case
return new drop addr panic true false int bool string mut
```

`&`, `&mut`, `*`, `:=`, `=`, `==`, `!=`, `<`, `<=`, `>`, `>=`, `&&`, `||`, `+`, `-`, `:`, `.`, `,`, `;`, `(`, `)`, `{`, `}`, `[`, and `]` are operators or delimiters.

At the end of a line, the lexer inserts a semicolon when the last token on that line is an identifier, an integer literal, a string literal, `true`, `false`, `int`, `bool`, `string`, `break`, `continue`, `return`, `)`, `]`, or `}`. An explicit `;` produces the same statement terminator. The final semicolon before a block's `}` may be omitted by the source. Lexing performs semicolon insertion first; the parser then sees both explicit and inserted semicolons as `statement_terminator` tokens.

An opening `{` that follows a header ending in an insertion-set token appears on the same line as that header. A line break before that `{` inserts a semicolon and the resulting token sequence is rejected by the grammar. The `struct` and `enum` keywords do not trigger insertion, so their declaration brace may be on the following line. A closing `}` followed by a line break is an insertion point in every context, including a structure declaration and a structure literal. `else` follows the preceding `}` on the same line.

## 3. Type Declarations

### 3.1 Type Expressions

```ebnf
type_expr      ::= named_type | pointer_type | borrow_type
named_type     ::= identifier [ "[" type_arg_list "]" ]
                   | "int" | "bool" | "string"
pointer_type   ::= "*" named_type
borrow_type    ::= "&" named_type | "&mut" named_type
type_arg_list  ::= type_expr { "," type_expr }
```

`*T` is a raw-pointer type, `&T` is a shared Borrow type, and `&mut T` is an exclusive mutable Borrow type. `int`, `bool`, `string`, `()`, and raw pointers are Copy types. A user-defined structure, enum, or new type is Copy only with its explicit `func (T) Copy() {}` marker and Copy stored values; otherwise an Owned value has unique ownership. Borrow types may occur wherever a `type_expr` is permitted, including fields, variant payloads, generic type arguments, parameters, local declarations, and return types. The compiler infers Borrow dependencies from Owner and Borrow transfer paths. No source syntax declares a dependency. When inference cannot trace a dependency, the Borrow use is a compile-time error and the program uses an Owned transfer or a raw pointer for manual management.

### 3.2 Structures, Variants, and Type Aliases

```ebnf
type_decl       ::= "type" identifier "struct" "{" { field_decl } "}"
                  | "type" identifier [ type_params ] "enum" "{" { variant_decl } "}"
                  | "type" identifier [ type_params ] "interface" "{" { interface_spec } "}"
                  | "type" identifier [ type_params ] "=" type_expr
                  | "type" identifier type_expr
type_params     ::= "[" type_parameter { "," type_parameter } "]"
type_parameter  ::= identifier [ ":" constraint ]
constraint      ::= identifier [ "[" type_arg_list "]" ]
interface_spec  ::= method_spec | embedded_interface
method_spec     ::= identifier "(" [ parameter_list ] ")" [ return_type ] statement_terminator
embedded_interface ::= identifier [ "[" type_arg_list "]" ] statement_terminator
field_decl      ::= [ "private" ] identifier type_expr statement_terminator
variant_decl    ::= [ "private" ] identifier [ "(" type_expr ")" ] statement_terminator
```

Structure fields are declared in order. A variant has at most one payload. Enum and interface declarations support type parameters. Type aliases may also declare type parameters and substitute them into their target. Generic functions use the same type-parameter syntax and support interface constraints. A type parameter may be constrained by an interface instantiation that uses itself or an earlier type parameter as an argument. Later type parameters cannot be referenced by an earlier constraint. A type parameter followed by `: Copy` requires every argument at that position to have Copy semantics. A user-defined enum is Copy only when it declares `func (T) Copy() {}` and every instantiated payload is Copy. A parameterized interface substitutes its type arguments into method and embedded-interface declarations. Interfaces remain constraint-only declarations and cannot be used as value types. The following declarations define two parameterized enum types:

```ryo
type Option[T] enum {
    None
    Some(T)
}

type Result[T, E] enum {
    Ok(T)
    Err(E)
}

type MaybeCopy[T: Copy] enum {
    None
    Some(T)
}
```

A new named type uses `type Name Existing`. A type alias uses `type Name = Existing`. By-value ownership recursion, type-alias cycles, and representation cycles in type declarations are compile-time errors.

### 3.3 Functions and Methods

```ebnf
func_decl       ::= "func" [ type_params ] [ receiver ] identifier "(" [ parameter_list ] ")"
                    [ return_type ] block
receiver        ::= "(" identifier type_expr ")"
                  | "(" type_expr ")"
parameter_list  ::= parameter { "," parameter }
parameter       ::= identifier type_expr | identifier "..." type_expr
return_type     ::= type_expr
```

A function returns at most one value. Omitting `return_type` means that the function returns `()`. A parameter list may contain at most one variadic parameter, written `...T`, and that parameter must be last. The variadic marker is part of the parameter type. A receiver may be a named value type, `&T`, or `&mut T`. The receiver variable name is optional; an omitted name is bound as `self`. `Drop` is a special structure method with the fixed receiver type `&mut T`; source code cannot call it directly.

```ryo
type Item struct {
    id int
}

func (item &Item) ID() int {
    return item.id
}

func (item &mut Item) SetID(id int) {
    item.id = id
}

func (item &mut Item) Drop() {
    item.id = 0
}

type Point struct { x int; y int }
```

`Copy` is a predeclared marker interface. Only `int`, `bool`, `string`, `()`, raw pointers, and shared Borrow values satisfy it intrinsically. `&mut T` does not satisfy it. A user-defined structure, enum, or new type satisfies `Copy` only when it declares `func (T) Copy() {}`, every stored value satisfies `Copy`, and the type has no `Drop` method. The marker method must have an empty body, is checked by the compiler, and is not callable as an ordinary method. A type parameter constraint `T: Copy` requires a Copy argument. Copy is a compile-time property. A type alias has the Copy semantics of its target. Interface syntax and static interface constraints are defined in [Interfaces](interfaces.md).

## 4. Statements

```ebnf
block              ::= "{" { statement } "}"
statement          ::= local_decl statement_terminator
                     | assignment statement_terminator
                     | expression statement_terminator
                     | if_stmt
                     | while_stmt
                     | switch_stmt
                     | "break" statement_terminator
                     | "continue" statement_terminator
                     | return_stmt statement_terminator
local_decl         ::= identifier ":=" expression
assignment         ::= location "=" expression
if_stmt            ::= "if" expression block [ "else" ( if_stmt | block ) ] [ statement_terminator ]
while_stmt         ::= "while" expression block [ statement_terminator ]
return_stmt        ::= "return" [ expression ]
switch_stmt        ::= "switch" expression "{" { case_clause } "}" [ statement_terminator ]
case_clause        ::= "case" pattern ":" { statement }
pattern            ::= identifier [ "(" identifier ")" ]
location           ::= identifier { "." identifier }
                     | "*" unary
                     | "(" "*" expression ")" "." identifier { "." identifier }
```

A local variable is introduced with `:=`. Names cannot be repeated in one scope; an inner scope may shadow an outer name. `break` and `continue` may occur only in the innermost `while`. A `switch` must cover every variant of the inspected value exactly once. `default` and fallthrough are not supported.

Every normally completing statement produces `()`. An Owned result of an expression statement is destroyed at the end of the statement. A function without a result uses `return`; every reachable exit from a function with a result uses `return expression`.

## 5. Expressions

```ebnf
expression       ::= logical_or
logical_or       ::= logical_and { "||" logical_and }
logical_and      ::= equality { "&&" equality }
equality         ::= comparison { ( "==" | "!=" ) comparison }
comparison       ::= additive { ( "<" | "<=" | ">" | ">=" ) additive }
additive         ::= multiplicative { ( "+" | "-" ) multiplicative }
multiplicative   ::= unary { "*" unary }
unary            ::= ( "-" | "!" | "&" | "&mut" | "*" ) unary | postfix
postfix          ::= primary { selector_suffix | call_suffix }
selector_suffix  ::= "." identifier
call_suffix      ::= "(" [ argument_list ] ")"
primary          ::= int_lit
                   | bool_lit
                   | string_lit
                   | unit_lit
                   | identifier
                   | struct_literal
                   | "(" expression ")"
argument_list    ::= expression { "," expression }
struct_literal   ::= identifier "{" field_init { "," field_init } "}"
field_init       ::= identifier ":" expression
```

Field selection and calls have the highest precedence, followed by unary operators, multiplication, addition and subtraction, relational comparison, equality comparison, `&&`, and `||`. Operators at the same precedence associate left-to-right. Unary operators associate right-to-left.

A selector is resolved from its left-hand expression. A selector whose base is a type instantiation selects an enum variant; a selector whose base is a value selects a structure field or method; a selector whose base is a package or module selects a declaration in that namespace. The parser uses the same selector form for all three cases.

### 5.1 Borrow, Raw Pointers, and Allocation

```ryo
item := new(Item{id: 1})
read := item.ID()
view := &item
edit := &mut item
edit.SetID(2)
p := addr(item)
value := (*p).id
edit.id = 3
(*p).id = 4
copy := new(Item{id: value})
```

`&x` creates a shared Borrow. `&mut x` creates an exclusive mutable Borrow. `addr(x)` obtains a raw pointer; `&` does not mean address-of. A raw pointer accesses a Copy field through `(*p).field`. Heap allocation uses the following form:

```ryo
a := new(Item{id: 1})
b := new(Item{id: 2})
```

`Item{id: 1}` without `new` constructs an Owned value in the current stack or temporary destination. `new(Item{id: 1})` constructs the value in Heap storage.

### 5.2 Variant Construction and Destructuring

```ryo
func find(id int) Option[Item] {
    if id < 0 { return None }
    return Some(new(Item{id: id}))
}

func load(id int) Result[Item, int] {
    if id < 0 { return Err(1) }
    return Ok(new(Item{id: id}))
}

```

When the expected type is known, `None`, `Some(v)`, `Ok(v)`, and `Err(e)` may be written directly. Without an expected type, use a qualified constructor such as `Option[Item].None` or `Result[Item, int].Err(1)`.

```ryo
func main() {
    switch load(1) {
    case Ok(item):
        if item.id > 0 { return }
    case Err(code):
        if code != 0 { return }
    }
}
```

`switch` evaluates its expression once. An Owned variant is consumed, and the active payload is bound to the case local; a Copy variant copies its payload.

### 5.3 Loops and Control Flow

```ryo
func count(limit int) int {
    i := 0
    running := true
    while running {
        if i >= limit {
            break
        }
        i = i + 1
        if i == 2 {
            continue
        }
    }
    return i
}
```

`while condition { ... }` evaluates the condition before every iteration. `break` exits the innermost loop. `continue` begins the next condition evaluation.

`string` is a Copy type whose value is an immutable UTF-8 byte sequence. A string literal has static storage duration. The language provides no string concatenation, indexing, mutation, or dynamic string construction. `panic()` has type `Never`, does not return, and terminates control flow. One panic mode applies to the entire compilation unit. `-panic=abort` is the default; `-panic=unwind` enables unwinding.

### 5.4 Scalar Operations, Conversions, and Explicit Destruction

```ryo
type UserID int

func compute(raw int) int {
    id := UserID(raw)
    value := int(id) + 2 * 3
    valid := value >= 0 && value != 9
    if !valid || value < 0 {
        return 0
    } else {
        return value
    }
}

func dispose() {
    item := new(Item{id: 1})
    drop(item)
}
```

Integer operations are `+`, `-`, `*`, and unary `-`. Comparisons are `<`, `<=`, `>`, `>=`, `==`, and `!=`. Boolean operations are `!`, `&&`, and `||`. An explicit conversion has the form `Target(value)` and accepts only Copy types in the same scalar family.

## 6. Complete Program Example

```ryo
package main

type Item struct {
    id int
}

type SameItem = Item

func (item &Item) ID() int {
    return item.id
}

func (item &mut Item) SetID(id int) {
    item.id = id
}

func load(id int) Result[Item, int] {
    if id < 0 {
        return Err(1)
    }
    return Ok(new(Item{id: id}))
}

func main() {
    value := load(7)
    switch value {
    case Ok(n):
        if n > 0 {
            return
        }
    case Err(code):
        if code != 0 {
            return
        }
    }
}
```

