# Ryo Syntax

This document is the formal syntax definition of Ryo. It uses Extended Backus-Naur Form: `::=` defines a production, `|` separates alternatives, `[...]` denotes an optional item, `{...}` denotes zero or more repetitions, and `(...)` groups items. Whitespace may occur between tokens. Newline handling is defined by the semicolon-insertion rules below.

## 1. Compilation Units

A source file begins with `package main`. No import declaration is defined.

```ebnf
source_file ::= "package" "main" statement_terminator
                { top_decl [ statement_terminator ] }
top_decl   ::= [ "private" ] ( type_decl | function_decl | method_decl | handler_decl )
statement_terminator ::= ";"
```

`private` may precede a type, type alias, function, method, handler, structure
field, or variant declaration. Its visibility is defined in
[Compiler Contract](compiler-contract.md).

## 2. Lexical Forms

```ebnf
identifier ::= letter { letter | digit | "_" }
letter     ::= "A".."Z" | "a".."z" | "_"
digit      ::= "0".."9"
int_lit    ::= digit { digit }
bool_lit   ::= "true" | "false"
nil_lit    ::= "nil"
unit_lit   ::= "(" ")"
string_lit ::= '"' { string_char | escape } '"'
string_char ::= any Unicode scalar value encoded as UTF-8 except '"', '\\', CR, and LF
escape     ::= "\\" ( "\\" | '"' | "n" | "r" | "t" | "0" | "x" hex_digit hex_digit )
hex_digit  ::= digit | "A".."F" | "a".."f"
```

Identifiers are case-sensitive. Integer literals use decimal notation and have
no fixed lexical range; constant semantics check their value after a target
primitive type is selected. The source text of a string literal is UTF-8 and
supports `\\`, `\"`, `\n`, `\r`, `\t`, `\0`, and `\xHH` escapes. The `\xHH`
escape contributes the single byte whose value is the hexadecimal number
`HH`. The resulting value's byte and storage semantics are defined in [String
and Byte Storage](string-and-byte-storage.md).
Character and floating-point literals are not part of the language. Comments
use `//` or `/* ... */`; block comments do not nest.

Reserved keywords are:

```text
package private type struct enum interface effect func if else while break continue switch case
return var discard true false nil mut handle handler with resume uses
```

`&`, `*`, `:=`, `=`, `==`, `!=`, `<`, `<=`, `>`, `>=`, `&&`, `||`, `+`, `-`, `/`, `%`, `<<`, `>>`, `|`, `^`, `:`, `.`, `,`, `;`, `(`, `)`, `{`, `}`, `[`, and `]` are operators or delimiters.

At the end of a line, the lexer inserts a semicolon when the last token on that line is an identifier, an integer literal, a string literal, `true`, `false`, `nil`, `break`, `continue`, `return`, `)`, `]`, or `}`. An explicit `;` produces the same statement terminator. The final semicolon before a block's `}` may be omitted by the source. Lexing performs semicolon insertion first; the parser then sees both explicit and inserted semicolons as `statement_terminator` tokens.

An opening `{` that follows a header ending in an insertion-set token appears on the same line as that header. A line break before that `{` inserts a semicolon and the resulting token sequence is rejected by the grammar. The `struct`, `enum`, and `effect` keywords do not trigger insertion, so their declaration brace may be on the following line. A closing `}` followed by a line break is an insertion point in every context, including a structure declaration and a structure literal. `else` follows the preceding `}` on the same line.

## 3. Declarations

### 3.1 Type Expressions

```ebnf
type_expr      ::= named_type | pointer_type | slice_type | unit_type | function_type
named_type     ::= identifier [ "[" type_arg_list "]" ]
pointer_type   ::= "*" type_expr
slice_type     ::= "[" "]" type_expr
unit_type      ::= "(" ")"
type_arg_list  ::= type_expr { "," type_expr }
```

`*T` is a pointer type. The pointee may itself be a compound type, for
example `*[]T`. Core type names are listed in
[Core Environment](core-environment.md).

### 3.2 Structures, Variants, and Type Aliases

```ebnf
type_decl       ::= "type" identifier "struct" "{" { field_decl } "}"
                  | "type" identifier [ type_params ] "enum" "{" { variant_decl } "}"
                  | "type" identifier [ type_params ] "interface" "{" { interface_spec } "}"
                  | "type" identifier [ type_params ] "effect"
                    "{" effect_operation { effect_operation } "}"
                  | "type" identifier [ type_params ] "=" type_expr
                  | "type" identifier type_expr
type_params     ::= "[" type_parameter { "," type_parameter } "]"
type_parameter  ::= identifier [ ":" constraint ]
constraint      ::= identifier [ "[" type_arg_list "]" ]
interface_spec  ::= method_spec | embedded_interface
method_spec     ::= identifier "(" [ parameter_list ] ")" [ return_type ] statement_terminator
effect_operation ::= identifier [ type_params ]
                     "(" [ parameter_list ] ")" [ return_type ] statement_terminator
embedded_interface ::= identifier [ "[" type_arg_list "]" ] statement_terminator
field_decl      ::= [ "private" ] identifier type_expr statement_terminator
variant_decl    ::= [ "private" ] identifier [ "(" type_expr ")" ] statement_terminator
```

The declaration forms include a new named type (`type Name Existing`), an
alias (`type Name = Existing`), a parameterized alias, a structure, an enum,
an interface, and an effect:

```ryo
type Item struct {
    id i32
}

type Point struct {
    x i32
    y i32
}

type UserID i32
type SameItem = Item

type Option[T] enum {
    None
    Some(T)
}

type ItemOption = Option[Item]

type CloneAlias[T] = Clone[T]

type Clone[T] interface {
    Clone() T
}

type Ask effect {
    value() i64
}
```

### 3.3 Functions and Methods

```ebnf
function_decl   ::= "func" identifier [ type_params ] "(" [ parameter_list ] ")"
                    [ return_type ] [ "uses" effect_set ] block
method_decl     ::= "func" receiver identifier "(" [ parameter_list ] ")"
                    [ return_type ] [ "uses" effect_set ] block
handler_decl    ::= "handler" receiver "{"
                    handler_operation { handler_operation } "}"
handler_operation ::= identifier [ type_params ]
                      "(" [ parameter_list ] ")" block
receiver        ::= "(" identifier type_expr ")"
                  | "(" type_expr ")"
parameter_list  ::= parameter { "," parameter } [ "," variadic_parameter ]
                  | variadic_parameter
parameter       ::= identifier type_expr
variadic_parameter ::= identifier "..." type_expr
return_type     ::= type_expr
effect_name     ::= named_type
effect_set      ::= "[" [ effect_name { "," effect_name } ] "]"
function_type   ::= "func" "(" [ type_list ] ")" [ return_type ]
                    [ "uses" ( effect_set | identifier ) ]
type_list       ::= type_expr { "," type_expr }
```

A receiver may be written with or without a variable name. It is passed by
value. The `...` parameter form is restricted to the final position by the
grammar. The receiver and method rules are defined in [Interfaces](interfaces.md).
Handler declarations contain one or more operation implementations. Each
operation uses the same parameter syntax; its result type is determined by the
enclosing `handle` expression. See
[Effect System](effect-system.md).
Omitting `uses` on a function, method, or function type and writing `uses []`
are equivalent: both declare an empty effect bound.

```ryo
type Item struct {
    id i32
}

type Point struct {
    x i32
    y i32
}

func (item Item) ID() i32 {
    return item.id
}

func (item Item) SetID(id i32) {
    item.id = id
}

func (item Item) Consume() i32 {
    return item.id
}
```

## 4. Statements

```ebnf
block              ::= "{" { statement } "}"
statement          ::= local_decl statement_terminator
                     | var_decl statement_terminator
                     | assignment statement_terminator
                     | expression statement_terminator
                     | if_stmt
                     | while_stmt
                     | switch_stmt
                     | "break" statement_terminator
                     | "continue" statement_terminator
                     | return_stmt statement_terminator
local_decl         ::= identifier ":=" expression
var_decl           ::= "var" identifier type_expr "=" expression
assignment         ::= location "=" expression
if_stmt            ::= "if" expression [ "case" enum_pattern ] block
                       [ "else" ( if_stmt | block ) ] [ statement_terminator ]
while_stmt         ::= "while" expression block [ statement_terminator ]
return_stmt        ::= "return" [ expression ]
switch_stmt        ::= "switch" expression "{" { case_clause } "}" [ statement_terminator ]
case_clause        ::= "case" enum_pattern ":" { statement }
enum_pattern       ::= named_type "." identifier
                        [ "(" ( identifier | "discard" ) ")" ]
location           ::= identifier { "." identifier }
                     | "*" unary
                     | "(" "*" expression ")" "." identifier { "." identifier }
```

The grammar has no `default` case or fallthrough statement. Patterns are not
general expressions.

`var name Type = expression` declares a local with an explicit type and
initializer.
`name := expression` remains the local declaration form whose type is inferred

## 5. Expressions

```ebnf
expression       ::= logical_or
logical_or       ::= logical_and { "||" logical_and }
logical_and      ::= bitwise_or { "&&" bitwise_or }
bitwise_or       ::= bitwise_xor { "|" bitwise_xor }
bitwise_xor      ::= bitwise_and { "^" bitwise_and }
bitwise_and      ::= equality { "&" equality }
equality         ::= comparison { ( "==" | "!=" ) comparison }
comparison       ::= shift { ( "<" | "<=" | ">" | ">=" ) shift }
shift            ::= additive { ( "<<" | ">>" ) additive }
additive         ::= multiplicative { ( "+" | "-" ) multiplicative }
multiplicative   ::= unary { ( "*" | "/" | "%" ) unary }
unary            ::= ( "-" | "!" | "&" | "*" ) unary | postfix
postfix          ::= primary { selector_suffix | index_suffix | call_suffix }
selector_suffix  ::= "." identifier
index_suffix     ::= "[" expression "]"
call_suffix      ::= "(" [ argument_list ] ")"
primary          ::= int_lit
                   | bool_lit
                   | nil_lit
                   | string_lit
                   | unit_lit
                   | slice_conversion
                   | identifier [ "[" type_arg_list "]" ]
                   | struct_literal
                   | handler_expr
                   | resume_expr
                   | "(" expression ")"
argument_list    ::= expression { "," expression }
struct_literal   ::= identifier "{" [ field_init { "," field_init } ] "}"
slice_conversion ::= "[" "]" type_expr "(" expression "," expression ")"
field_init       ::= identifier ":" expression
handler_expr     ::= "handle" handler_body "with" handler_group
handler_group    ::= "{" expression statement_terminator
                    { expression statement_terminator } "}"
handler_body     ::= expression | block
resume_expr      ::= "resume" "(" [ expression ] ")"
```

Field selection and calls have the highest precedence, followed by unary
operators, multiplication and division, addition and subtraction, shifts,
relational comparison, equality comparison, bitwise `&`, bitwise `^`, bitwise
`|`, `&&`, and `||`. Operators at the same precedence associate left-to-right.
Unary operators associate right-to-left.
The integer operators `/`, `%`, `<<`, `>>`, `&`, `|`, and `^` use the
precedence levels shown in the grammar. Their operand types and result rules
are defined in [Primitive Types](primitive-types.md).

The same selector form spells field access, method selection, and qualified enum
variant selection.

### 5.1 Pointers

```ryo
item := Item{id: 1}
p := &item
value := (*p).id
(*p).id = 4
var absent *Item = nil
```

`nil` is a null pointer literal. Its pointer type is determined by the
expected type; it cannot determine a variable's type by itself. Its pointer
value and alignment requirements are defined in
[Semantic Model](semantic.md).

`&item` obtains a `*T` pointer to an addressable location.
`*p` reads or writes through a pointer. Pointer validity, alignment,
object lifetime, and aliasing requirements are defined in
[Undefined Behavior and Optimization](undefined-behavior-and-optimization.md).
For structure field selection, `p.field` implicitly dereferences `p` as many
times as needed to reach the structure containing `field`; it is equivalent to
the corresponding explicit chain of `*` operations followed by `.field`.
Thus, if `p` has type `***User`, `p.age` and `(**p).age` select the same field.
This rule applies to field selection; explicit `*` remains available when the
pointer value itself or a specific intermediate pointee is needed.
Pointer equality is defined by [Semantic Model](semantic.md). Pointer
arithmetic and pointer subtraction are not supported; `*T + integer`,
`*T - integer`, and pointer subtraction are compile-time errors.

### 5.2 Variant Construction and Destructuring

```ryo
func find(id i32) Option[Item] {
    if id < 0 { return Option.None }
    return Option.Some(Item{id: id})
}
```

An enum variant is selected through its enum type name. Type arguments may be
omitted when the expected enum type, the payload, or a type alias determines
them; otherwise they must be supplied on the type name, as in `Option[Item].None`.
Payloadless variants are values, while payload variants require either a
binding or the explicit `discard` pattern. A payloadless variant must not have
either form.

An `if case` statement tests one enum variant and makes its payload binding
available only in the success block. The optional `else` block runs when the
scrutinee has another variant.

```ryo
func main() {
    switch find(1) {
    case Option.Some(item):
        if item.id > 0 { return }
    case Option.None:
        return
    }
}
```

The single-variant form is:

```ryo
func show(result Option[Item]) {
    if result case Option.Some(item) {
        print(item)
    } else {
        print("missing")
    }
}
```

### 5.3 Loops and Control Flow

```ryo
func count(limit i32) i32 {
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

### 5.4 Scalar Operations and Conversions

```ryo
type UserID i32

func compute(raw i32) i32 {
    id := UserID(raw)
    value := i32(id) + 2 * 3
    valid := value >= 0 && value != 9
    if !valid || value < 0 {
        return 0
    } else {
        return value
    }
}

```

## 6. Complete Program Example

```ryo
package main

type Item struct {
    id i32
}

type SameItem = Item

type Option[T] enum {
    None
    Some(T)
}

func (item Item) ID() i32 {
    return item.id
}

func (item Item) SetID(id i32) {
    item.id = id
}

func load(id i32) Option[Item] {
    if id < 0 {
        return Option.None
    }
    return Option.Some(Item{id: id})
}

func main() {
    value := load(7)
    switch value {
    case Option.Some(item):
        if item.id > 0 {
            return
        }
    case Option.None:
        return
    }
}
```

