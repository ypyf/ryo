# Coding Guidelines

## Direct Abstractions

Each abstraction directly owns and implements its behavior and state. Do not
add wrappers, proxies, nested implementation types, or forwarding functions
that only delegate to another object.
