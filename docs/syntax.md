# Ryo Syntax

This document is the formal syntax definition of Ryo. It uses Extended Backus-Naur Form: `::=` defines a production, `|` separates alternatives, `[...]` denotes an optional item, `{...}` denotes zero or more repetitions, and `(...)` groups items. Whitespace may occur between tokens. Newline handling is defined by the semicolon-insertion rules below.

## 1. Compilation Units

A source file begins with `package main`. No import declaration is defined.

```ebnf
source_file ::= "package" "main" statement_terminator
                { top_decl [ statement_terminator ] }
top_decl   ::= [ "private" ] ( type_decl | function_decl | method_decl )
statement_terminator ::= ";"
```

`private` may precede a type, type alias, function, method, structure field, or
variant declaration. Its visibility is defined in
[Compiler Contract](compiler-contract.md).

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
return new drop addr panic true false int bool string u8 mut
```

`&`, `&mut`, `*`, `:=`, `=`, `==`, `!=`, `<`, `<=`, `>`, `>=`, `&&`, `||`, `+`, `-`, `:`, `.`, `,`, `;`, `(`, `)`, `{`, `}`, `[`, and `]` are operators or delimiters.

At the end of a line, the lexer inserts a semicolon when the last token on that line is an identifier, an integer literal, a string literal, `true`, `false`, `int`, `bool`, `string`, `u8`, `break`, `continue`, `return`, `)`, `]`, or `}`. An explicit `;` produces the same statement terminator. The final semicolon before a block's `}` may be omitted by the source. Lexing performs semicolon insertion first; the parser then sees both explicit and inserted semicolons as `statement_terminator` tokens.

An opening `{` that follows a header ending in an insertion-set token appears on the same line as that header. A line break before that `{` inserts a semicolon and the resulting token sequence is rejected by the grammar. The `struct` and `enum` keywords do not trigger insertion, so their declaration brace may be on the following line. A closing `}` followed by a line break is an insertion point in every context, including a structure declaration and a structure literal. `else` follows the preceding `}` on the same line.

## 3. Declarations

### 3.1 Type Expressions

```ebnf
type_expr      ::= named_type | pointer_type | borrow_type | unit_type
named_type     ::= identifier [ "[" type_arg_list "]" ]
                   | "int" | "bool" | "string" | "u8"
pointer_type   ::= "*" named_type
borrow_type    ::= "&" named_type | "&mut" named_type
unit_type      ::= "(" ")"
type_arg_list  ::= type_expr { "," type_expr }
```

`*T`, `&T`, and `&mut T` are type forms. Core type names are listed in
[Core Environment](core-environment.md).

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

The declaration forms include a new named type (`type Name Existing`), an
alias (`type Name = Existing`), a parameterized alias, a structure, an enum,
and an interface:

```ryo
type Item struct {
    id int
}

type Point struct {
    x int
    y int
}

type UserID int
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
```

### 3.3 Functions and Methods

```ebnf
function_decl   ::= "func" identifier [ type_params ] "(" [ parameter_list ] ")"
                    [ return_type ] block
method_decl     ::= "func" receiver identifier "(" [ parameter_list ] ")"
                    [ return_type ] block
receiver        ::= "(" identifier type_expr ")"
                  | "(" type_expr ")"
parameter_list  ::= parameter { "," parameter } [ "," variadic_parameter ]
                  | variadic_parameter
parameter       ::= identifier type_expr
variadic_parameter ::= identifier "..." type_expr
return_type     ::= type_expr
```

A receiver may be written with or without a variable name. Methods may use a
value, shared Borrow, or mutable Borrow receiver. The `...` parameter form is
restricted to the final position by the grammar. The receiver and method rules
are defined in [Interfaces](interfaces.md).

```ryo
type Item struct {
    id int
}

type Point struct {
    x int
    y int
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

func (Point) Copy() {}

func (item Item) Consume() int {
    return item.id
}
```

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
pattern            ::= expression
location           ::= identifier { "." identifier }
                     | "*" unary
                     | "(" "*" expression ")" "." identifier { "." identifier }
```

The grammar has no `default` case or fallthrough statement.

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
                   | identifier [ "[" type_arg_list "]" ]
                   | struct_literal
                   | "(" expression ")"
argument_list    ::= expression { "," expression }
struct_literal   ::= identifier "{" [ field_init { "," field_init } ] "}"
field_init       ::= identifier ":" expression
```

Field selection and calls have the highest precedence, followed by unary operators, multiplication, addition and subtraction, relational comparison, equality comparison, `&&`, and `||`. Operators at the same precedence associate left-to-right. Unary operators associate right-to-left.

The same selector form spells field access, method selection, and qualified enum
variant selection.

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

The allocation and Borrow behavior of these forms is defined in
[No-GC Memory Model](no-gc-memory-model.md).

### 5.2 Variant Construction and Destructuring

```ryo
func find(id int) Option[Item] {
    if id < 0 { return Option.None }
    return Option.Some(new(Item{id: id}))
}
```

An enum variant is selected through its enum type name. Type arguments may be
omitted when the expected enum type, the payload, or a type alias determines
them; otherwise they must be supplied on the type name, as in `Option[Item].None`.
Payloadless variants are values, while payload variants take one argument.
Case patterns use the same selector syntax and may bind one payload name.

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

## 6. Complete Program Example

```ryo
package main

type Item struct {
    id int
}

type SameItem = Item

type Option[T] enum {
    None
    Some(T)
}

func (item &Item) ID() int {
    return item.id
}

func (item &mut Item) SetID(id int) {
    item.id = id
}

func load(id int) Option[Item] {
    if id < 0 {
        return Option.None
    }
    return Option.Some(new(Item{id: id}))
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

