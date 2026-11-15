# Coding Guidelines

## Direct Abstractions

Each abstraction directly owns and implements its behavior and state. Do not
add wrappers, proxies, nested implementation types, or forwarding functions
that only delegate to another object.

## Test General Rules

Prefer tests of general rules and observable behavior. Add a special-case test
only when it covers distinct semantics or a concrete regression; do not assert
internal token or AST shapes when the behavior is already covered.
Do not write tests that assert obsolete syntax, options, or other deleted
features are rejected.
