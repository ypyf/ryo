# Ryo String and Byte Storage

This document records the current provisional `string` design and its byte
storage. The design may be replaced; it does not establish a stable string ABI.
Formatting is defined in [Print](print.md).

## Value and Storage

`string` is an immutable, non-owning view of an arbitrary byte sequence. Its
length counts bytes, not Unicode code points. Bytes need not be valid UTF-8
and may include `0`. A nonempty string refers to that many readable bytes in
live storage; an empty string has no readable byte and may have a null pointer.

A `string` value contains a byte pointer followed by a target-sized unsigned
length. Copying or returning the value copies those two components. It does
not copy the bytes, extend their storage lifetime, or release storage. The
language provides no mutation through a `string` value.

String equality compares byte sequences: two strings are equal when they have
the same byte length and every byte at the same offset is equal. `!=` is the
negation of this relation. Empty strings compare equal regardless of their
data pointer.

`string` is a primitive type, distinct from `[]u8` and from the library type
`std/vec.Vec[u8]`. No implicit conversion between these types is defined.

## String Literals

A string literal initially produces an untyped string constant. Its contextual
typing and default type `string` are defined in [Constants](constants.md).
Each unescaped Unicode scalar value in the UTF-8 source contributes its UTF-8
encoding. The `\xHH` escape contributes
one byte with hexadecimal value `HH`; `\\`, `\"`, `\n`, `\r`, `\t`, and `\0`
contribute their defined single byte values. Thus a literal may contain
bytes that are not valid UTF-8.

Materialized string constants, including constant concatenation results, use
immutable static storage for the duration of the program. Copying or returning
a string constant does not change that storage lifetime.

```ryo
func main() {
    a := "你好";
    b := "\xFF";
    c := "\xC3\xA9";
    print(a);
    print(b);
    print(c);
}
```

`a` contains the UTF-8 encoding of the two source characters; `b` contains
one byte `0xFF`; `c` contains bytes `0xC3` and `0xA9`. All three are valid
`string` values. A literal does not create mutable byte storage.

## Target Representation

The LLVM representation is the target layout of the aggregate
`{ pointer, target-sized unsigned byte length }`, in that order. The two
components use their natural target alignments; aggregate padding and size
follow the selected target layout. Function parameters and results follow the
ordinary aggregate ABI in [Compiler Design](compiler-design.md#internal-calling-convention).
