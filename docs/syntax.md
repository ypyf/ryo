# Ryo Syntax

This document is the formal syntax definition of Ryo. It uses Extended Backus-Naur Form: `::=` defines a production, `|` separates alternatives, `[...]` denotes an optional item, `{...}` denotes zero or more repetitions, and `(...)` groups items. Whitespace, including line breaks, may occur between tokens. Statement termination is defined by the explicit semicolon rules below.

## 1. Compilation Units

A source file contains zero or more imports followed by top-level items.
Conditional declarations may contain further imports and top-level items.
Module and import semantics are defined in [Modules](modules.md).

```ebnf
source_file ::= { import_decl ";" } { top_level_item }
top_level_item ::= top_decl | compile_error_call ";"
import_decl ::= qualified_import | named_import
qualified_import ::= "import" string_lit [ "as" identifier ]
named_import ::= "import" "{" import_item { "," import_item } [ "," ] "}" "from" string_lit
import_item ::= import_name [ "as" identifier ]
import_name ::= identifier { "." identifier }
top_decl   ::= { attribute } [ "pub" ] ( type_decl | function_decl | extern_func_decl | c_export_decl )
             | [ "pub" ] ( const_decl | generic_const_decl | var_decl | let_decl ) ";"
             | instance_decl | test_decl | if_decl
test_decl  ::= "test" [ identifier | string_lit ] block
attribute  ::= "@" identifier [ "(" identifier ")" ]
if_decl           ::= "if" expression declaration_block
                    { "else" "if" expression declaration_block }
                    [ "else" declaration_block ]
declaration_block ::= "{" { import_decl ";" | top_level_item } "}"
compile_error_call ::= "compile_error" [ "[" type_arg_list "]" ] call_suffix
```

A module-level `if` contains declaration blocks. Each reached condition must
be a compile-time `bool`. See [Conditional compilation](semantic.md#conditional-compilation).

Only `compile_error_call` is permitted as a top-level expression statement.
Generic arguments and argument count are checked semantically.

Declarations are private to their module by default. Use `pub` before a
type, function, type-owned method, module-level binding, named structure
field, or positional field to make it public. Methods and operations inside `interface`, `effect`
and `error` declarations accept `pub` independently of their enclosing type.
Enum variants, embedded interfaces, instance declarations and instance members
take no visibility modifier. See [Visibility](modules.md#visibility).

`qualified_import` binds a module qualifier. `named_import` binds each listed
module-exported symbol to an unqualified name; an `as` clause changes the local
binding name. An import name may select a member such as `Option.Some` within
the exporting module. The two import forms may be used together. The `from`
keyword belongs only to `named_import` and is reserved throughout the source
language.

## 2. Lexical Forms

```ebnf
identifier ::= letter { letter | digit | "_" }
letter     ::= "A".."Z" | "a".."z" | "_"
digit      ::= "0".."9"
int_lit    ::= decimal_lit | hexadecimal_lit | binary_lit
decimal_lit ::= digit { digit }
hexadecimal_lit ::= "0x" hex_digit { hex_digit }
binary_lit ::= "0b" ("0" | "1") { "0" | "1" }
float_lit  ::= decimal_float | hexadecimal_float
decimal_float ::= decimal_lit "." decimal_lit [ decimal_exponent ]
                | decimal_lit decimal_exponent
decimal_exponent ::= ("e" | "E") [ "+" | "-" ] decimal_lit
hexadecimal_float ::= "0x" hex_digit { hex_digit }
                      [ "." hex_digit { hex_digit } ] binary_exponent
binary_exponent ::= ("p" | "P") [ "+" | "-" ] decimal_lit
char_lit   ::= "'" ( char_scalar | char_escape ) "'"
char_scalar ::= any Unicode scalar value encoded as UTF-8 except "'", '\\', CR, and LF
char_escape ::= "\\" ( "'" | '"' | "\\" | "n" | "r" | "t" | "0"
                      | "x" hex_digit hex_digit
                      | "u" hex_quad | "U" hex_quad hex_quad )
hex_quad   ::= hex_digit hex_digit hex_digit hex_digit
bool_lit   ::= "true" | "false"
nil_lit    ::= "nil"
string_lit ::= '"' { string_char | escape } '"'
string_char ::= any Unicode scalar value encoded as UTF-8 except '"', '\\', CR, and LF
escape     ::= "\\" ( "\\" | '"' | "n" | "r" | "t" | "0" | "x" hex_digit hex_digit )
hex_digit  ::= digit | "A".."F" | "a".."f"
```

Identifiers are case-sensitive. Integer literals use decimal, hexadecimal,
or binary notation and have no fixed lexical range. Integer, floating-point, character, Boolean,
and string literals initially produce untyped constants. Their values, contextual
typing, and default types are defined in [Constants](constants.md). The source
text of a string literal is UTF-8 and supports `\\`, `\"`, `\n`, `\r`, `\t`, `\0`, and `\xHH` escapes.
The `\xHH` escape consumes exactly two hexadecimal digits and contributes
one byte. Both uppercase and lowercase digits are accepted; missing or
non-hexadecimal digits are lexical errors. Following characters are processed
normally, so `"\x410"` has the same bytes as `"A0"`. Decoded bytes are not
interpreted as further escapes. String literals remain untyped byte constants
until a context selects a type or defaulting selects `[N]u8`, as defined in
[Constants](constants.md).

An adjacent `c"..."` is a C string literal with the same byte escapes and an
appended NUL. It has type `*const ffi.c_char`; unlike ordinary strings it is not an
untyped byte constant. Its storage and validity rules are defined in
[C Interoperability](c-interop.md#records-pointers-and-strings).

A character literal denotes exactly one Unicode scalar value: a code point
from U+0000 through U+10FFFF, excluding U+D800 through U+DFFF. Its source text
must contain one UTF-8 encoded scalar or one escape. The escapes `\xHH`,
`\uHHHH`, and `\UHHHHHHHH` denote the scalar's numeric value and require
exactly two, four, and eight hexadecimal digits, respectively. Simple escapes
have the same values as in strings, with `\'` additionally denoting U+0027.
Empty literals, multiple scalars, malformed UTF-8, invalid escapes, and
out-of-range or surrogate values are lexical errors. No Unicode normalization
is performed; `'é'` is valid, while a literal containing `e` followed by a
combining acute accent contains two scalars and is invalid.

Floating-point literals use a decimal point or exponent, for example `1.5`,
`1e3`, and `1.5e-2`. Hexadecimal forms require a binary exponent, for example
`0x1.8p+1` (three). Exponent digits are decimal in both forms. Digits are
required on both sides of a written decimal point: `.5` and `1.` are not
floating-point literals. A point followed by no digit remains a separate `.`
token; this preserves selectors and `...`. A recognized exponent marker must
be followed by its optional sign and at least one digit, with `_` allowed
before or between those digits. Integer and floating-point digit sequences
accept `_` after their first digit, including consecutive and trailing
separators. The same rule applies after a base prefix, so `0x_ff` and
`0b1010_0011` are valid. The required digit in a prefixed sequence or exponent
cannot be omitted, so `0x_` and `1e_` remain errors. Type suffixes are not
supported. A leading sign is a unary operator, not part of the literal. `NaN`
and infinity have no dedicated literal spellings. `f32`, `f64`, and `f128` use
ordinary named-type syntax, as defined in [Floating-Point Types](floating-point.md).

Comments use `//` or `/* ... */`; block comments do not nest.

Reserved keywords are:

```text
import as from pub align type struct enum interface instance for effect error func if else while break continue switch case test catch
return var let true false nil mut const control resume uses Self extern defer noreturn void unknown is
```

`private` is an ordinary identifier.
`export` is a contextual declaration marker, not a reserved lexer keyword.
`void` is a keyword naming the incomplete type. `unknown` is a keyword that
marks an incomplete nominal type declaration and is not a type expression. The string
following `extern` or `export` must decode to `"C"`.

`&`, `*`, `:=`, `=`, `+=`, `-=`, `*=`, `/=`, `%=`, `&=`, `|=`, `^=`, `<<=`, `>>=`, `==`, `!=`, `<`, `<=`, `>`, `>=`, `&&`, `||`, `|>`, `+`, `-`, `!`, `~`, `/`, `%`, `<<`, `>>`, `|`, `^`, `:`, `.`, `..`, `...`, `,`, `;`, `(`, `)`, `{`, `}`, `[`, `]`, and `@` are operators or delimiters.

The lexer recognizes `;` as an explicit semicolon token. Line breaks are
whitespace and never create tokens or terminate productions. The lexer never
generates a semicolon token implicitly, including at end of file.

The parser requires an explicit `;` wherever a production below contains one.
Simple statements, imports, interface method specifications, effect
operations, and declarations without bodies have an explicit terminator.
Each named structure field or enum variant requires a comma unless it
immediately precedes the closing `}`. Positional fields are comma-separated
with an optional trailing comma. A block statement and a declaration with a body
end at their closing `}` and do not require an additional semicolon, except
that a generic constant declaration always ends with `;`. No general
rule is inferred from the token before or after a line break.

Commas retain their ordinary list and composite-literal meaning. Structure
fields and enum variants may have one optional trailing comma. A trailing comma
is allowed only where the corresponding list production permits it and is
independent of line breaks.

## 3. Declarations

Variable and constant binding annotations, named parameters and receivers,
and structure fields use `:`. A variadic parameter places `:` before `...`.
Callable result types follow the closing `)` directly, without `:`. This rule
applies to functions, methods, interface methods, effect operations and
implementations, external declarations, exports, and function types.

```ryo
var count: usize = 10;
let initial: usize = count;
const limit: usize = 100;
type Item struct { value: u8 }
func read(value: u8) u8 { return value; }
func collect(values: ...u8) {}
type Predicate = func(u8) bool;
type NativePredicate = extern "C" func(u8) bool;
```

`align` is a reserved declaration modifier. It takes one compile-time integer
expression. Type alignment follows the type name and generic parameters,
or the positional field list for a newtype. Object and field alignments follow
the declared type. The modifier may occur only once on a declaration.

```ryo
pub type CacheLine align(64) struct { value: u8 }
var counter: u32 align(64);
pub type Packet struct { pub payload: u8 align(32) }
pub type Pair(pub i32, pub bool align(32)) align(64) struct {}
```

The alignment expression and its layout consequences are specified in
[Ryo Alignment](alignment.md).

`align` is also accepted on addressable `var` and `let` declarations. Enum
variants cannot carry an alignment declaration.

Generic bounds use the same separator, as in `T: Reader` and `N: usize`.
Inferred declarations (`var x = value`, `let x = value`, `const x = value`, and `x := value`)
have no type annotation. Type constructors, unnamed parameter types, enum
payload types, and type definitions are not value annotations: `[N]T`,
`func(T) U`, `Some(T)`, `type ID(u64) struct {}`, and `type Alias = u64;` retain those
forms.

### 3.1 Type Expressions

```ebnf
type_expr      ::= named_type | pointer_type | slice_type | array_type | tuple_type | grouped_type | anonymous_struct_type | function_type | c_function_type | self_type | typeof_type
typeof_type    ::= "typeof" "(" ( type_expr | expression ) ")"
named_type     ::= qualified_name [ "[" type_arg_list "]" ] | "void"
self_type      ::= "Self"
qualified_name ::= identifier [ "." identifier ]
pointer_type   ::= "*" [ "const" ] type_expr
slice_type     ::= "[" "]" [ "const" ] type_expr
array_type     ::= "[" expression "]" type_expr
inferred_array_type ::= "[" "_" "]" type_expr
tuple_type     ::= "()" | "(" type_expr "," [ type_expr { "," type_expr } [ "," ] ] ")"
                 | "(" { type_expr "," } "..." identifier [ "," ] ")"
grouped_type   ::= "(" type_expr ")"
anonymous_struct_type ::= "struct" "{" [ anonymous_field_decl { "," anonymous_field_decl } [ "," ] ] "}"
anonymous_field_decl ::= identifier ":" type_expr
function_type  ::= "func" "(" [ callable_type_parameters [ "," ] ] ")" [ return_type ]
                   [ "uses" effect_set ]
c_function_type ::= "extern" '"C"' "func" "(" [ callable_type_parameters [ "," [ "..." ] ] ] ")"
                    [ return_type ]
callable_type_parameters ::= callable_type_parameter { "," callable_type_parameter }
callable_type_parameter ::= [ identifier ":" ] type_expr
type_arg_list  ::= generic_argument { "," generic_argument }
generic_argument ::= [ "..." ] ( type_expr | expression )
```

In ordinary and C function types, each fixed parameter may independently
include a name followed by `:`. Named and unnamed parameters may be mixed,
as in `func(index: usize, bool) u8`. Names may repeat. The C variadic marker
`...` remains unnamed and must come last.

`unknown` is accepted only in `type Name unknown;`, not in a type expression.
`void` accepts no type arguments.
`typeof(expression)` and `typeof(type_expr)` are type expressions. Their
operands use the corresponding ordinary expression or type syntax and scope
lookup.

`*T` is a writable pointer type and `*const T` is a read-only pointer type.
`[]T` is a writable slice type and `[]const T` is a read-only slice type.
The optional `const` qualifier applies to the directly pointed-to value or
slice elements. It does not recursively qualify nested pointers. A pointee
may itself be a compound type, for example `*[]T`; `[N]T` is a fixed-size
array type. `const` is accepted only after a pointer `*` or slice `[]`
constructor; it is not a standalone value type or a variable declaration
modifier. For example, `[N]*const T` is an array of read-only pointers.

`[_]T` is an inferred-length array form, not a distinct array type. It is
permitted in an array literal and in a `var` or `let` declaration with an initializer.
In a type pattern, `[_]T` instead matches a fixed-size array of any length and
does not capture that length. In both forms, `_` is syntax rather than an
identifier. Other type positions require an explicit length expression.

Postfix brackets retain the same written form for indexing and generic
application. Their interpretation is determined by the resolved base: a value
is indexed; a generic declaration receives generic arguments. A following
selector does not change that interpretation, so `rows[0].len` selects the
length of the indexed row.

Generic arguments are interpreted according to the corresponding parameter
kind: a type parameter takes a `type_expr`; a value parameter takes an
`expression` that must satisfy its constant-expression rules. A bare identifier
may be either form; the parser preserves the ambiguous source form for type
checking to resolve against the declared parameter kind. Array lengths use the
same expression grammar. Type checking determines whether an expression is a
valid integer or Boolean constant expression; calls and expressions depending
on runtime values are rejected in a constant position.
See [Type System Specification](semantic.md) and
[Fixed-Size Arrays](fixed-arrays.md) for their semantics. Primitive and
built-in names are listed in
[Core Environment](core-environment.md); standard library types are exported
by the modules listed in [Standard Library](standard-library.md).
An imported symbol may be referenced with `alias.Name`; import qualification
is defined in [Modules](modules.md). A symbol selected by a named import is
written directly with its local binding name.

`Self` is a type expression in interface method specifications and in the
signature and body of a method or effect implementation. Its binding and validity rules
are defined in [Type System Specification](semantic.md) and
[Interfaces](interfaces.md).

### 3.2 Structures, Variants, and Type Aliases

```ebnf
type_decl       ::= "type" identifier [ type_params ] ( [ alignment_clause ] type_body | newtype_body )
newtype_body    ::= positional_fields [ alignment_clause ] "struct" "{" { method_decl } "}"
positional_fields ::= "(" positional_field { "," positional_field } [ "," ] ")"
positional_field ::= [ "pub" ] type_expr [ alignment_clause ]
type_body       ::= [ "extern" '"C"' ] "struct" "{" { field_decl "," | method_decl } [ field_decl ] "}"
                  | [ underlying_type ] "enum" "{" { variant_decl "," | method_decl } [ variant_decl ] "}"
                  | "interface" "{" { interface_spec } "}"
                  | "effect" "{" effect_operation { effect_operation } "}"
                  | "error" "{" error_operation { error_operation } "}"
                  | "=" ( type_expr | interface_composition ) ";"
                  | "unknown" ";"
underlying_type ::= "(" type_expr ")"
alignment_clause ::= "align" "(" compile_time_integer_expression ")"
compile_time_integer_expression ::= expression
type_params     ::= "[" type_parameter { "," type_parameter } "]"
type_parameter  ::= identifier [ ":" constraint ]
constraint      ::= "effects" | type_expr | interface_composition
interface_composition ::= named_type { "+" named_type }
interface_spec  ::= method_spec | embedded_interface
method_spec     ::= [ "pub" ] identifier [ type_params ] "(" [ interface_parameter_list ] ")"
                    [ return_type ] [ "uses" effect_set ]  ";"
interface_parameter_list ::= interface_self_parameter [ "," [ parameter_list ] ]
                           | parameter_list
interface_self_parameter ::= "self" | "*" [ "const" ] "self"
effect_operation ::= [ "pub" ] [ "suspend" ] identifier [ type_params ]
                     "(" [ parameter_list ] ")" [ return_type ] ";"
error_operation ::= [ "pub" ] identifier [ type_params ] "(" [ parameter_list ] ")" ";"
embedded_interface ::= qualified_name [ "[" type_arg_list "]" ] ";"
field_decl      ::= [ "pub" ] identifier ":" type_expr [ alignment_clause ]
variant_decl    ::= identifier [ "(" type_expr ")" ] [ "=" expression ]
```

An embedded interface entry declares a prerequisite constraint on the
implementing type. Its methods retain their original interface owners;
[Interfaces](interfaces.md#prerequisite-interfaces) defines satisfaction and lookup.

An interface method may declare its own parameter list between its name and
parameter list, as in `write[H: Hasher](*self, state: *H)`. These parameters
use the same type and constant parameter forms as other generic declarations
and are scoped to that method signature. An Interface-instance method repeats
the corresponding parameter list after its method name. A call may supply the
complete list after the method name, for example
`Hashable(i32).hash[StableHasher](value, state)`; omitting it requests ordinary
call-site inference.

A parameter constraint that resolves to an interface declares a type
parameter, as in `T: Reader`. A constraint that resolves to a built-in integer
or `bool` type declares a scalar constant parameter, as in `N: u8` or `B: bool`.
A fixed byte-array constraint `[N]u8` declares an array-valued constant
parameter. A symbolic length `N` must be declared separately; omission of
its application argument follows [generic argument inference](semantic.md#generic-argument-inference).
Slice constraints such as `[]const u8` do not declare a generic value parameter.
Aliases to these supported constraint types retain their value kinds.
This distinction is determined by semantic name resolution and type shape,
not by spelling. Generic argument lists may mix types and constants in
declaration order, for example `Buffer[i32, 12, true]` or `f["aa"]`.

A newtype places one or more positional fields in parentheses before `struct`.
Its body may contain methods only. Each field accepts its own `pub` and
`align` modifiers.
`type Pair(i32, bool) struct {}` has two fields, while
`type Wrapped((i32, bool)) struct {}` has one tuple field.
An alias uses `=` and ends with `;`.

Examples of type declarations follow.

```ryo
type Item struct {
    id: i32,
}

type Point struct {
    x: i32,
    y: i32,
}

type UserID(i32) struct {
    pub func value(self: Self) i32 { return self[0]; }
}

type SameItem = Item;

type Option[T] enum {
    None,
    Some(T),

    pub func empty() Self { return Self.None; }
    pub func wrap(value: T) Self { return Self.Some(value); }
}

type ItemOption = Option[Item];

type EqualAlias[Rhs] = Equal[Rhs];

type Readable interface {
    Read(self) []const u8;
    ReadPtr(*self) []const u8;
}

type Equal[Rhs] interface {
    Equal(self, other: Rhs) bool;
    With(other: Rhs) Self;
}

type Ask effect {
    value() i64;
}

type Process effect {
    suspend wait() bool;
}
```

An enum may optionally specify a direct built-in integer type in parentheses
before `enum`, as in `type Status(i32) enum { Ready = 1, Done, }`. A variant may
specify an expression after `=`. The expression must be a compile-time integer
constant, and this syntax is valid only for integer-backed enums.

An enum without a declared integer representation uses the optimization-
permitted layout described in [Ryo Alignment](alignment.md). The syntax does
not expose or freeze its discriminant storage. C ABI enum declarations, when
supported by a target ABI profile, use a separate explicit representation and
are not inferred from an ordinary enum.

The optional `suspend` modifier is permitted only on ordinary effect
operations. Its invocation and continuation rules are defined in
[Deferred Continuations for Effect Operations](continuation-runtime.md).

### 3.3 Functions and Methods

```ebnf
function_decl   ::= "func" identifier [ function_type_params ] "(" [ parameter_list ] ")"
                    [ return_type ] [ "uses" effect_set ]  block
extern_func_decl ::= "extern" "func" identifier "(" [ parameter_list ] ")"
                     [ return_type ] [ "uses" effect_set ]  [ "as" string ] ";"
                   | "extern" '"C"' "func" identifier "(" [ c_parameter_list ] ")"
                     [ return_type ] [ "as" string ] ";"
c_parameter_list ::= parameter_list_fixed | parameter { "," parameter } "," "..."
c_export_decl    ::= "export" '"C"' "func" identifier "(" [ parameter_list_fixed ] ")"
                     [ return_type ] [ "as" string ] block
method_decl     ::= { attribute } [ "pub" ] function_decl
instance_decl   ::= "instance" [ function_type_params ] named_type "for" type_expr
                    "{" { instance_member } "}"
instance_member ::= { attribute } function_decl | { attribute } control_decl
control_decl    ::= "control" identifier [ type_params ]
                    "(" [ parameter_list ] ")" [ "uses" effect_set ]
                     block
parameter_list  ::= parameter_list_fixed | parameter_list_variadic
parameter_list_fixed ::= parameter { "," parameter } [ "," ]
parameter_list_variadic ::= [ parameter { "," parameter } "," ]
                            variadic_parameter [ "," ]
parameter       ::= [ "const" ] identifier ":" ( type_expr | interface_composition )
variadic_parameter ::= identifier ":" "..." type_expr
return_type     ::= result_type | "noreturn"
result_type     ::= named_type | pointer_type | slice_type | array_type | tuple_type | typeof_type
                  | anonymous_struct_type | function_type | self_type
effect_name     ::= named_type
effect_set      ::= "{" [ effect_item { "," effect_item } ] "}"
effect_item     ::= effect_name | ".." identifier
function_type_params ::= "[" { type_parameter "," } [ "..." ] type_parameter [ "," ] "]"
```

Omitting a callable result type means `()`; a function body may reach its end
normally with that result. An explicit empty-tuple result is written `()`.
`noreturn` specifies the built-in `Never` result type. `noreturn` may appear only in callable
return type positions and cannot be used as a general-purpose type name. A
`control` implementation has no operation result annotation and cannot use
`noreturn`.

A Type-owned method is a function defined directly inside a structure, enum,
or newtype declaration. Write its unqualified name after `func`. A method can
appear before or after a field or variant. Its closing brace ends the method
without a comma. Use `pub func` to make a method public.

In `instance C for T`, `C` names an interface or effect and `T` is the
target type. The resolved declaration of `C` determines which
[instance rules](semantic.md#instance-declarations) apply. Only an interface
instance may declare explicit instance parameters. Only an effect instance
may use `control`. Write `pub` on the interface method or effect operation
that declares the signature. Its implementation inherits that visibility.

An interface instance is declared as
`instance I for T { ... }`. Its body contains Interface-instance methods,
written `func method(...) { ... }`; each method obtains its owner from the
instance declaration. An empty interface instance has an empty body, as in
`instance Marker for Foo {}`. The interface may have generic arguments, and
both the interface and target type may use module qualification. The target
names the implementation owner; member parameters explicitly declare value
or pointer receivers.

A Type-owned method can use the enclosing type's generic parameters in its
signature and body without redeclaring them. Both method forms may introduce
additional generic parameters after the method name. In both forms, `self` is an
ordinary parameter name and its type is written explicitly. In an
implementation, `Self` denotes the
resolved owner type; the interface declaration's receiver shorthands
are available only in interface specifications. Methods can be called as
`Owner.method(args)` or `value.method(args)`. The value form is a contextual
shorthand that supplies the value as the first argument. An omitted owner is
resolved from the receiver type and the available interface instances; it is
valid only when exactly one matching owner exists.
Selecting the method and any automatic address-taking require semantic
analysis. The type-qualified form has only its written arguments. Call and
argument rules are defined in [Type System Specification](semantic.md) and
[Interfaces](interfaces.md).

Functions and instances may declare a final type pack as `[...T]` or
`[...T: Constraint]`. In a tuple type, a final `...T` expands that pack,
as in `(...T)` or `(Head, ...T)`. The parentheses form a tuple even when
the expansion contributes only one component. A tuple rest pattern after
`is` follows the separate pattern grammar.

The `...` parameter form is restricted to the final position by the grammar.
A parameter list may contain one optional trailing comma. Parameter packs are
compile-time sequences. They may be iterated with `...args |item| { ... }` or
expanded into a call as `callee(...args)`. Generic arguments may be expanded as
`callee[...T](...)` or `constant(...N)`. Pack declarations and their typing
rules are defined in [Generic Parameters](semantic.md#generic-parameters).

Call arguments may also expand ordinary tuple values with `...tuple`. The tuple
expression is evaluated once, and its components are supplied in order as
separate arguments. Arrays and slices are ordinary single arguments. A tuple
value and a parameter pack remain distinct concepts. Argument matching,
conversions, and evaluation order are defined in
[Generic Parameters](semantic.md#generic-parameters). Method and method-set
rules are defined in [Interfaces](interfaces.md).

A direct parameter annotation may name an interface or constraint alias, as in
`func render(value: Drawable)`. This is shorthand for an anonymous constrained
type parameter; its inference rules are defined in
[Generic Parameters](semantic.md#generic-parameters).

A named function parameter may be prefixed with `const`, as in
`func render[N: usize](const text: [N]u8)`. Its argument is supplied in the
ordinary call argument list; see [Compile-time value parameters](semantic.md#compile-time-value-parameters).

A function may declare a final heterogeneous variadic parameter as
`args: ...any`, as in `func count(args: ...any) usize`. `args` is a compile-time
sequence, and calls infer one element type per trailing argument. The form
`func print_args[T: Display](args: ...T)` checks each pack element against the
interface constraint. Here `any` is a variadic parameter marker, not a runtime
element type. A pack name may only appear in expansion or compile-time
iteration. Pack placement, constraints, and explicit generic arguments are defined in
[Generic Parameters](semantic.md#generic-parameters).
Within an interface method specification, `self`, `*self`, or `*const self`
may appear only as the first parameter. They expand during parsing to
`self: Self`, `self: *Self`, or `self: *const Self`, respectively. In every other
parameter position, `self` is an ordinary identifier and needs an explicit
type. The forms `self: T`, `self: *T`, and `self: *const T` are ordinary
explicitly typed parameters; `Self` adds no implicit method parameter.

An effect implementation is declared as `instance E for T { ... }`. Its members
use ordinary `function_decl` syntax or `control name(...) { ... }`. A private
operation can only be implemented for a target type declared in the effect's
module. Both forms
write the receiver as their first explicit parameter, using `self: T`,
`self: *T`, or `self: *const T` (or another parameter name); `Self` denotes the
named owner `T`.
An addressable `|>` entry or a value temporary may supply a pointer receiver
through the same implicit address conversion as an ordinary method call. A
temporary is materialized for the handled expression, and this conversion is
resolved during type checking. A `func` implementation retains ordinary
function-return semantics and is adapted to resume automatically when invoked by effect
dispatch. This adaptation is semantic shorthand, established after name and
type resolution. A `control` implementation may explicitly use `resume` and
has no written result type. Its body completion and `return` rules are defined
in [Effect control results](semantic.md#effect-control-results).
Its effect requirements use the same `uses` bound as other function declarations.

`uses` lists contain named effect definitions. The contextual constraint
`effects` declares a row parameter. A bound expands it with
`..R`. Row arguments are inferred. See [Effect System](effect-system.md)
for row meaning, omitted-bound inference and handler result inference.

Explicit C records, incomplete types, native function pointers, `extern "C"`
imports and `export "C"` definitions are specified in
[C Interoperability](c-interop.md). Explicit C signatures do not accept
`uses`. C exports require a fixed arity. The optional `pub` precedes `export "C"`
and controls only Ryo module visibility. C record construction keeps the
existing `Color{r: 230, g: 41, b: 55, a: 255}` form.

Tuple types and values are positional. Parentheses without a comma are grouping,
so a one-element tuple requires a trailing comma. Anonymous structure types use
`struct { field: Type }`; contextual structure initializers use
`{ field: expression }` and require an expected nominal or anonymous structure
type. These forms and their ambiguity rules are defined in
[Product types](semantic.md#product-types).

An `extern "C" func` declaration has no type parameter list or body and ends with
`;`. Its parameter and result types are concrete C boundary types. It does not
define or expand to a Ryo function body. Its native symbol, visibility, effect
contract, and ABI requirements are defined in
[External Functions](external-functions.md).

```ryo
type Vec3 struct {
    x: i32,
    y: i32,
    z: i32,

    func new(x: i32, y: i32, z: i32) Vec3 {
        return Vec3{
            x: x,
            y: y,
            z: z,
        };
    }

    func dot(self: *const Vec3, other: *const Vec3) i32 {
        return self.x * other.x + self.y * other.y + self.z * other.z;
    }

    func identity(value: Self) Self {
        return value;
    }
}

func example() i32 {
    let v1 = Vec3.new(1, 2, 3);
    let v2 = Vec3.new(1, 2, 3);
    let direct = Vec3.dot(&v1, &v2);
    let sugar = v1.dot(&v2);
    return direct + sugar;
}
```

For a parameterized owner, a type-qualified call may omit the owner's concrete
arguments. The omitted arguments are inferred from the method arguments and
the expected result type. A value call obtains the arguments from the base
value.

```ryo
type Marker[T] struct {
    func identity(value: T) T {
        return value;
    }
}

func example() i64 {
    let explicit = Marker[i64].identity(9);
    let inferred = Marker.identity(9);
    return explicit + inferred;
}
```

Owner and method argument lists are independent. Either list may be omitted
when the call supplies enough information. The complete inference rules,
including the current owner's binding for otherwise undetermined parameters,
are defined in [Generic argument inference](semantic.md#generic-argument-inference).

### 3.4 Generic Constants

```ebnf
generic_const_decl ::= "const" identifier constant_params [ ":" type_expr ]
                       "=" ( expression | block )
constant_params ::= "(" constant_parameter { "," constant_parameter } [ "," ] ")"
constant_parameter ::= [ "..." ] type_parameter
```

A generic constant is a module-level declaration with an expression or block
initializer. Its terminator is `;`, including when the initializer is a block.
An explicit result annotation follows the generic parameter list:

```ryo
const size(T): usize = sizeof(T);
const identity(N: usize) = { return N; };
const value_at(...N: usize): usize = N[0];
```

The generic parameter list uses parentheses. A final `...T` declares a type
pack; a final `...N: type` declares a compile-time value pack.
A pack may be empty at an application site.

Applications also use parentheses: `size(i32)` and `identity(3)`. Their
arguments may denote types or constant values, according to the resolved
declaration. Function and type generic argument lists continue to use brackets.

A block initializer is a compile-time evaluation body, not a general-purpose
block expression. Application, result typing, and the permitted statements are
defined in [Generic Constants](generic-constants.md).

## 4. Statements

```ebnf
block              ::= "{" { statement } "}"
statement          ::= local_decl ";"
                     | var_decl ";"
                     | let_decl ";"
                     | const_decl ";"
                     | assignment ";"
                     | expression ";"
                     | defer_stmt
                     | block
                     | if_stmt
                     | while_stmt
                     | compile_time_expansion
                     | switch_stmt
                     | "break" ";"
                     | "continue" ";"
                     | return_stmt ";"
defer_stmt         ::= "defer" expression ";"
const_decl         ::= "const" identifier [ ":" type_expr ] "=" expression
let_decl           ::= "let" identifier [ ":" ( type_expr | interface_composition | inferred_array_type ) ] [ alignment_clause ] "=" expression
local_decl         ::= identifier ":=" expression
var_decl           ::= "var" identifier ":" ( type_expr | interface_composition ) [ alignment_clause ] [ "=" expression ]
                     | "var" identifier "=" expression
                     | "var" identifier ":" inferred_array_type [ alignment_clause ] "=" expression
assignment         ::= expression assign_op expression
assign_op          ::= "=" | "+=" | "-=" | "*=" | "/=" | "%="
                     | "&=" | "|=" | "^=" | "<<=" | ">>="
if_stmt            ::= "if" expression [ "case" enum_pattern ] block
                       [ "else" ( if_stmt | block ) ]
while_stmt         ::= "while" expression block
compile_time_expansion ::= "..." expression "|" [ expansion_binding "," ] expansion_binding "|" block
expansion_binding  ::= identifier | "_"
return_stmt        ::= "return" [ expression ]
switch_stmt        ::= "switch" expression "{" { case_clause } "}"
case_clause        ::= "case" ( "_" | enum_pattern | expression ) ":" { statement }
enum_pattern       ::= enum_variant_ref
                        [ "(" ( identifier | "_" ) ")" ]
enum_variant_ref   ::= ( named_type | self_type ) "." identifier | identifier
type_pattern       ::= type_expr
```

The syntax of `if`, `while`, and `switch` is independent of whether the
controlling expression is constant.
The [conditional compilation rules](semantic.md#conditional-compilation)
determine which branches receive semantic checking.

`name := expression` declares a local mutable variable with an inferred type.
It is not permitted at module scope. `var` declares a mutable variable with
an optional type annotation under the existing initialization rules. `align`
may follow the object's type to give its storage an explicit alignment.
The shorthand `:=` has no alignment modifier. `let`
declares an immutable variable and requires an initializer, with an optional
type annotation. Both `var` and `let` are permitted at module and local scope.
`const` declares a compile-time constant, including generic constants under
[Generic Constants](#34-generic-constants).

A standalone block introduces a lexical scope and ends at its closing `}`.
`defer` requires a call expression after removing grouping parentheses. Name
resolution and type checking establish whether that expression denotes an
executable call. Deferred calls are primitive statements, with registration
and scope-exit semantics defined in [Defer](defer.md).

The grammar has no `default` keyword or fallthrough statement. `_` is the
optional default case. Patterns are not general expressions. A switch
dispatches on an enum value, integer, or Boolean value; a value case is a
constant expression. Case expressions and enum
patterns share some spellings, so the scrutinee type determines which form is
checked. Type patterns are available through `is`, not as switch cases.
Within an enum payload pattern, `_` denotes the ignore pattern; every other
identifier denotes a payload binding.
Switch selection and case validity are defined in
[Conditional compilation](semantic.md#conditional-compilation) and
[Generic Constants](generic-constants.md#specialization-and-selected-branches).

`compile_time_expansion` is a statement that expands a tuple body once per
component. Use `|item|` for the component or `|index, item|` to bind its
position as well. Either binding can be discarded with `_`.
The iterable expression ends at the first top-level `|`; parenthesize a bitwise-OR
expression used as the iterable. Its tuple shape and per-component types are
determined by ordinary type checking, as defined in
[Compile-time tuple expansion](semantic.md#compile-time-tuple-expansion).

`const name = expression;` or `const name: Type = expression;` declares a
compile-time value binding at module level or in a statement block. The initializer is required. Binding,
constant-expression, and typing rules are defined in
[Constants](constants.md#compile-time-value-bindings).

`var` and `let` declarations are permitted at module level and in statement
blocks. Their position determines whether they declare global or local storage;
[Global variables](semantic.md#global-variables) defines global storage and
initialization.

`var name = expression` is the standard inferred mutable declaration. `let name =
expression` is the corresponding immutable declaration. Each type
is inferred from the initializer under the ordinary inference and defaulting
rules. Inside a statement block, `name := expression` is an alternate spelling
defined to be equivalent to `var name = expression`; it is only available for
local mutable variables.
`var name: Type = expression` declares a variable
with an explicit type and initializer. In a local declaration, the complete
annotation may instead constrain the inferred type, as in
`var x: fmt.Display = Point{x: 2, y: 3};`. For the separate form `var name: [_]T =
expression`, the initializer's fixed-array type supplies the omitted length
and must have element type `T`. `var name: Type` declares a variable with an
explicit type and no initializer. Reading an uninitialized local or subobject
has the behavior specified in
[Undefined Behavior and Optimization](undefined-behavior-and-optimization.md).
The assignment grammar parses an expression on the left; semantic checking
requires an assignable location, including a variable, field, pointer
dereference, or slice element. Parsing does not determine addressability from
a restricted spelling of the left operand.
Compound assignments are syntactic sugar for reading a location, applying the
corresponding binary operator, and assigning the result to that same location.
The location is evaluated once. Evaluation order and type requirements are
defined in [Assignment](semantic.md#assignment).

## 5. Expressions

Top-level test declarations are defined in [Testing](testing.md).

```ebnf
expression       ::= catch_expr
catch_expr       ::= ( pipeline_expr | block ) { "catch" ( catch_clause
                                    | "{" [ catch_clause { [ "," ] catch_clause } [ "," ] ] "}" ) }
catch_clause     ::= catch_pattern "=>" ( block | expression )
/* An omitted inter-clause comma is valid only after a block-bodied clause. */
catch_pattern    ::= "_" | error_operation_call
error_operation_call ::= identifier [ "[" type_arg_list "]" ]
                         { "." identifier [ "[" type_arg_list "]" ] }
                         "(" [ catch_argument_list ] ")"
catch_argument_list ::= ( identifier | "_" )
                        { "," ( identifier | "_" ) } [ "," ]
pipeline_expr    ::= logical_or { pipeline_step } | block pipeline_step { pipeline_step }
pipeline_step    ::= "|>" logical_or
logical_or       ::= logical_and { "||" logical_and }
logical_and      ::= bitwise_or { "&&" bitwise_or }
bitwise_or       ::= bitwise_xor { "|" bitwise_xor }
bitwise_xor      ::= bitwise_and { "^" bitwise_and }
bitwise_and      ::= equality { "&" equality }
equality         ::= comparison { ( "==" | "!=" ) comparison }
comparison       ::= shift { ( "<" | "<=" | ">" | ">=" ) shift }
                   | type_predicate
type_predicate   ::= type_expr "is" type_pattern
type_pattern     ::= type_expr | array_pattern
array_pattern    ::= "[" "_" "]" type_pattern
tuple_pattern    ::= "(" "..." [ "," ] ")"
                  | "(" type_pattern "," { type_pattern "," }
                        "..." [ identifier ] [ "," ] ")"
shift            ::= additive { ( "<<" | ">>" ) additive }
additive         ::= multiplicative { ( "+" | "-" ) multiplicative }
multiplicative   ::= unary { ( "*" | "/" | "%" ) unary }
unary            ::= ( "-" | "!" | "~" | "&" | "*" ) unary | postfix
postfix          ::= primary { selector_suffix | index_suffix | slice_suffix | call_suffix }
selector_suffix  ::= "." identifier
index_suffix     ::= "[" expression "]"
slice_suffix     ::= "[" [ expression ] ".." [ expression ] "]"
call_suffix      ::= "(" [ argument_list ] ")"
primary          ::= int_lit
                   | float_lit
                   | char_lit
                   | bool_lit
                   | nil_lit
                   | string_lit
                   | slice_conversion
                   | composite_conversion
                   | qualified_name [ "[" type_arg_list "]" ]
                   | self_type "." identifier
                   | c_string_literal
                   | struct_literal
                   | contextual_struct_literal
                   | tuple_literal
                   | array_literal
                   | function_literal
                   | resume_expr
                   | align_cast_expr
                   | "(" expression ")"
argument_list    ::= call_argument { "," call_argument } [ "," ]
call_argument    ::= "..." expression | generic_argument
c_string_literal ::= "c" string  (* no intervening whitespace *)
struct_literal   ::= named_type "{" [ field_init { "," field_init } [ "," ] ] "}"
contextual_struct_literal ::= "{" [ field_init { "," field_init } [ "," ] ] "}"
tuple_literal    ::= "()" | "(" expression "," [ expression { "," expression } [ "," ] ] ")"
array_literal    ::= ( array_type | inferred_array_type )
                     "{" [ expression { "," expression } [ "," ] ] "}"
function_literal ::= literal_signature "=>" ( logical_or | block )
literal_signature ::= identifier
                    | "(" [ literal_parameter_list ] ")" [ ":" return_type ] [ "uses" effect_set ]
literal_parameter_list ::= literal_parameter { "," literal_parameter }
literal_parameter ::= identifier [ ":" type_expr ]
composite_conversion ::= ( array_type | slice_type | tuple_type | "(" pointer_type ")" ) "(" expression ")"
slice_conversion ::= "[" "]" [ "const" ] type_expr "(" expression "," expression ")"
field_init       ::= identifier ":" expression
resume_expr      ::= "resume" "(" [ expression ] ")"
align_cast_expr  ::= "align_cast" "(" expression ")"
```

Named conversion targets use ordinary call syntax. Parenthesize a pointer
target as in `(*i32)(value)` to distinguish conversion from dereferencing
a call result. A slice constructor accepts a pointer and length.
Access the slice field of a newtype with `value[0]`.


A slice suffix uses `..` as a separator, not a standalone range operator.
An omitted start is normalized to zero; an omitted end uses the length of the
already evaluated base. See [Range slicing](pointers-and-slices.md#range-slicing).

`|>` installs one provider around the computation on its left. Pipelines
associate left to right, so `body |> A |> B` means `(body |> A) |> B`; `B` is
outer to `A`. Provider expressions are evaluated once, from the outermost
provider inward before the body runs. Install additional providers by adding
pipeline steps. Effects propagate through ordinary calls and pipelines
according to the enclosing `uses` row. Handler result and continuation rules
are defined in [Effect control results](semantic.md#effect-control-results).

A trailing `catch` applies to the entire pipeline, including when the first
operand is a block. As a statement, `{ work(); } |> provider catch _ => ();`
ends with a single semicolon after the catch clause.

Function literals use `=>` between the signature and the body. A single
parameter may omit parentheses when the signature consists of just its name.
`x => x + 1` and `(x) => x + 1` are equivalent. Both forms use the expected
function type to infer missing types. Use parentheses for zero or multiple
parameters, explicit type annotations, or a `uses` clause.

```ryo
let increment: func (i32) i32 = x => x + 1;
let twice: func (i32) i32 = x => { return x * 2; };
let zero: func () i32 = () => 0;

let ascending = (a: i32, b: i32): bool => a < b;
let descending = (a: i32, b: i32): bool => {
    return a > b;
};
```

An expression body returns the expression's value. A block body uses ordinary
function return rules, so a final expression statement does not implicitly
return its value. Without an explicit return, normal completion returns `()`.
An unparenthesized expression body ends before a following `|>` or `catch`.
These suffixes apply to the enclosing expression. A chain such as
`source |> v => emit(v * 2) |> printer` therefore groups as
`(source |> (v => emit(v * 2))) |> printer`.
To include a pipeline or `catch` inside an expression body, parenthesize the
body, as in `v => (work(v) |> handler)`, or use a block body with an explicit
return when a value is required. These rules apply to function literals in
every expression context.

In a handler position, a closure, ordinary named function, type-qualified
method can implement a matching single-operation effect when that operation
is an ordinary function operation.
Control operations cannot be implemented this way. The handler context
selects the effect and operation, while the function retains its ordinary
function type everywhere else. Effects can be named in `uses` lists, but an
effect name is not a value type annotation.

`catch` clauses match error-operation calls or use `_` as a fallback. A single
clause may omit the outer braces. In a braced catch expression, a comma
separates expression-bodied clauses, and a final comma is optional. A statement
block body may omit its following comma because its closing brace ends the
body. See [Error catches](effect-system.md#error-catches) for result and
matching semantics.

A field or variant before a method requires a comma. A final comma before
`}` is optional for fields and variants. Structure literal fields, function-call
argument lists, and function, method, interface, control, and effect-operation
parameter lists also allow a trailing comma. A comma may not replace the explicit
semicolon required by a statement, import, interface specification, effect
operation declaration, or declaration without a body.

### Style Note

For a single-line declaration or expression, the trailing comma is normally
omitted. This applies to structures, structure literals, enums, and function
parameter lists. For example:

```ryo
type A struct { x: i32 }
let value = A{x: 1};
type One enum { Value }
func f(value: i32) i32 { return value; }
```

Multiline forms commonly retain a trailing comma for consistency when adding
another field, variant, or parameter later.

Field selection and calls have the highest precedence, followed by unary
operators, multiplication and division, addition and subtraction, shifts,
relational comparison, equality comparison, bitwise `&`, bitwise `^`, bitwise
`|`, `&&`, and `||`. Operators at the same precedence associate left-to-right.
Unary operators associate right-to-left.
`is` occupies the relational-comparison level but does not chain. Its left
operand is type syntax, and its right operand is type-pattern syntax, not a
value expression. Use `!(T is u8)` to negate a predicate. Thus
`T is u8 || T is u64` combines two predicates, while `T is U is V` is invalid.
Type patterns reuse type syntax; capture positions, name lookup, and binding
scope are defined in [Compile-time type predicates](semantic.md#compile-time-type-predicates).
`==` and `!=` retain this grammar when using the standard `Eq` protocol. Their
checked call expansion and operand evaluation rules are defined in
[Equality Protocol](equality.md); no operator-declaration syntax is introduced.
The integer operators `/`, `%`, `<<`, `>>`, `&`, `|`, and `^` use the
precedence levels shown in the grammar. Their operand types and result rules
are defined in [Primitive Types](primitive-types.md).

`sizeof` and `alignof` use ordinary call syntax with one type argument, for
example `sizeof(u32)`, `alignof(*const Item)`, or `sizeof([]const u8)`. Their argument
denotes a type rather than a runtime value. Generic functions may pass a type
parameter in the same position, as in `sizeof(T)`.

The dot selector spells field access, method selection, and qualified enum
variant selection. Semantic analysis resolves the leftmost expression to
determine which form applies. A selector whose left side has the form
`Interface(Type)` is an explicit Interface-instance owner selector; the
parenthesized type is an owner argument, not a runtime call argument. For a
fixed-array base, `.len` selects the array's type-level length as a `usize`
value. For a slice base, `.len` and `.ptr` select value properties of the
slice; they are not source-level fields, and the property selection is not
addressable or assignable.

The source forms `value.method(args)` and `p.field` when `p` is a pointer
require resolved types or declarations before their implied operations can be
made explicit. They are semantic shorthands, not parser rewrites. Their
behavior is defined in [Type System Specification](semantic.md) and
[Pointers and Slices](pointers-and-slices.md). Purely syntactic shorthands,
such as the interface first-parameter forms above, may be normalized by the
parser; see [Compiler Design](compiler-design.md).

### 5.1 Pointers

```ryo
item := Item{id: 1};
let p = &item;
let value = (*p).id;
(*p).id = 4;
let absent: *Item = nil;
let items: []Item = nil;
```

Pointer expressions use `&` for address-of and `*` for dereference.
`usize(p)` uses ordinary explicit conversion syntax. Element offsets use
the existing additive expressions `p + n` and `p - n` and compound assignments
`p += n` and `p -= n`. Pointer and slice behavior, including field-selection
auto-dereference, is defined in
[Pointers and Slices](pointers-and-slices.md).
`&T{...}` takes the address of an anonymous object initialized from the
structure literal. Each evaluation creates a fresh object; binding extension
and expression-context lifetimes follow the general object rules, independently
of whether the initializer is constant. A value temporary such as `T{...}` or
`make_value()` supplies its address to a method whose first parameter is `*T`
or `*const T`. The storage lasts through the call.
`&[N]T{...}` and `&[_]T{...}` take the address of an anonymous object
initialized from the array literal and produce `*[N]T`; the inferred length
is determined by the literal's element count. This pointer can implicitly
convert to `[]T` or `[]const T` where a slice is expected, as defined in
[Pointers and Slices](pointers-and-slices.md).
`ptr_cast[*T](pointer)` is the built-in explicit conversion to pointer type
`*T`; `ptr_cast[*const T](pointer)` targets a read-only pointer type.
`align_cast(pointer)` targets the pointer type required by its surrounding
expression and applies the alignment-checking rules in [Ryo Alignment](alignment.md).
The target pointer type is inferred from that surrounding context.

### 5.2 Variant Construction and Destructuring

```ryo
func find(id: i32) Option[Item] {
    if id < 0 { return Option.None; }
    return Option.Some(Item{id: id});
}
```

In a method where `Self` denotes `Option[T]`, `Self.None` and `Self.Some(value)`
select variants of that exact enum type. The same qualification is valid in
patterns such as `case Self.Some(value)`. A return of type `Self` also provides
enough context for `return Option.None;`.

An enum variant may also be selected through its enum type name or through a
direct variant binding. Type arguments may be omitted when the expected enum
type, the payload, or a type alias determines them. Otherwise, supply them
on the type name, as in `Option[Item].None`. A bare variant name in a pattern
follows ordinary name resolution, so a named import can provide the direct binding. Payloadless
variants are values, while payload variants require either a binding or the
explicit `_` pattern. A payloadless variant must not have either form.

An `if case` statement tests one enum variant and makes its payload binding
available only in the success block. The optional `else` block runs when the
scrutinee has another variant.

```ryo
func main() {
    switch find(1) {
    case Option.Some(item):
        if item.id > 0 { return; }
    case Option.None:
        return;
    }
}
```

The single-variant form is:

```ryo
func show(result: Option[Item]) {
    if result case Option.Some(item) {
        fmt.print(item);
    } else {
        fmt.print("missing");
    }
}
```

### 5.3 Loops and Control Flow

```ryo
func count(limit: i32) i32 {
    i := 0;
    let running = true;
    while running {
        if i >= limit {
            break;
        }
        i = i + 1;
        if i == 2 {
            continue;
        }
    }
    return i;
}
```

### 5.4 Scalar Operations and Conversions

A newtype constructor takes one argument per positional field. For example,
`type Pair(i32, bool) struct {}` permits `Pair(2, true)`. Use `pair[0]`
and `pair[1]` for field access. See
[Construction of new named types](semantic.md#construction-of-new-named-types).

```ryo
type UserID(i32) struct {}

func compute(raw: i32) i32 {
    let id = UserID(raw);
    let value = id[0] + 2 * 3;
    let valid = value >= 0 && value != 9;
    if !valid || value < 0 {
        return 0;
    } else {
        return value;
    }
}
```
## Compile-time diagnostic call

`compile_error(message)` uses ordinary call syntax, takes exactly one value
argument, and accepts no generic arguments. See
[compile-time diagnostics](semantic.md#compile-time-diagnostics).
