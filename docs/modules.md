# Ryo Modules

## Module Model

A module is a source directory. The directory passed to a compiler command is
the root module and has package name `main`. Its directly contained source
files form that module. A module imported by path is a subdirectory of the
root module; its directly contained source files form one module. Nested
directories are loaded only when imported.

For example, given this source tree:

```text
app/
    main.ryo
    math/
        integer.ryo
    collections/
        vector/
            vector.ryo
```

`import "math"` loads the `app/math` module, and
`import "collections/vector"` loads `app/collections/vector`.

Every source file in one module begins with the same `package` identifier.
The root module uses `package main`. An imported module may use any package
identifier, but all files in that directory must use the same one. The
package identifier does not have to match the directory name and is not used
to resolve imports. Module identity is determined by the directory resolved
from the root-relative import path, not by the package identifier.

Each source file declares its own imports. An imported name is available only
in the file that declares that import. There are no implicit imports,
wildcard imports, or re-exports.

The root module's files are merged for declaration checking. The root module
must contain exactly one entry function named `main`, declared without a
receiver, parameters, or an explicit result type. The entry function must be
declared in the root module. An imported module may define an ordinary
function named `main`; it is not an entry function and is referenced through
its module qualifier.

## Imports

An import path is the decoded value of its string literal. A path whose first
component is `std` names a standard library module and must contain at least
one following component. Every other valid path names a local module
directory relative to the root module directory.

```ryo
import "math"
import "collections/vector" as vector
import "std/io"
import "std/collections/vector"
```

An ordinary local import path is a slash-separated sequence of identifier
components. Each component must satisfy the identifier spelling rules in
[Syntax](syntax.md) and must not be a reserved keyword. Components use ASCII
letters, digits, and underscores, begin with a letter or underscore, and
contain no Unicode characters. Path components are case-sensitive. A local
path has no leading or trailing slash, `.` or `..` component, file extension,
or platform-specific separator. The compiler resolves it to a descendant
directory of the root, never relative to the importing file or module.

The `std/` prefix is reserved. A path whose first component is exactly `std`
must have at least one following component and resolves only as a standard
library path. Bare `std` is invalid as an import path. No local directory can
provide or shadow a `std/...` import. Standard library paths use the same
component spelling, case, and separator rules, with the `std` component
followed by one or more module components.

The compiler does not case-fold local import paths. On a case-insensitive file
system, differently cased paths that resolve to the same accessible
directory identify the same module; the compiler must not treat them as
distinct modules. On a case-sensitive file system, distinct directories
whose names differ only by case are distinct modules. If the file system
cannot represent two such directories, they cannot identify two distinct
modules in that compilation.

### Local Path Resolution Requirements

The compiler resolves a local import using filesystem operations relative to
the root module directory. It must not interpret an import as an absolute path,
current-working-directory path, drive path, network path, alternate data
stream, or device path. The path grammar excludes the separators and syntax
used for these forms; implementations must not reinterpret a valid Ryo path
as one of them.

Before loading a module, the compiler normalizes the root-relative path and
verifies that the resolved directory remains beneath the root module
directory. No import may escape the root, including through symbolic links,
Windows reparse points or junctions, or other filesystem redirections.
Every path component below the root must be an ordinary directory entry, not
a symbolic link, reparse point, or special filesystem entry. The final entry
must be a directory. Source files loaded from it must be ordinary regular
files. On Windows, reserved device names are not valid module path
components. A path that violates any of these requirements is a compile-time
error. Mount points, bind mounts, or other filesystem redirections that make
a module path resolve outside the root are also forbidden.

Path normalization removes no user-provided `.` or `..` component; those
components are rejected by the path grammar. The compiler uses the resolved
directory as module identity and retains its normalized root-relative path
for diagnostics. If two spellings resolve to the same filesystem directory,
they denote one module. The compiler must not case-fold paths to manufacture
distinct identities. Cycle detection, load deduplication, and duplicate-import
checks operate on resolved module identity, so alternate spellings of the
same directory cannot evade these checks.

The compiler recognizes only filenames with the lowercase `.ryo` extension.
A source file is hidden when its filename begins with `.`. Hidden files are
excluded. Eligible source filenames must be valid UTF-8. Only regular files
directly contained in the module directory are loaded; the compiler does not
recursively scan subdirectories. A subdirectory becomes a module only when
imported. These rules do not use platform-specific hidden-file attributes.

An imported directory must contain at least one non-hidden regular `.ryo`
source file. An empty directory is not a module. These rules also apply to
the root module.

The optional alias is the module qualifier. Without an alias, the final path
component is the qualifier. An alias must not conflict with another import
alias in the same file. Import aliases form a file-level namespace separate
from the module's shared top-level declaration namespace, so an alias may
have the same spelling as a top-level declaration. In expression contexts,
local declarations take precedence over import aliases, which take
precedence over module-level declarations when resolving the first name of a
selector. In type and declaration-name contexts, an explicit qualified name
resolves its first component as an import alias. A local declaration in any
nested lexical scope may shadow an import alias under ordinary lexical-scope
rules; separate scopes may independently shadow the same alias. Repeating
the same resolved module in one source file is a compile-time error, even
with a different alias.

For a standard library import, the module is identified by its canonical
`std/...` path, independent of import aliases. Repeated imports of the same
standard library module in one source file are rejected by the same rule as
repeated local imports.

An import qualifier is a namespace, not a runtime value. A module's public
declarations are referenced through that qualifier:

```ryo
package main
import "math"

func main() {
    result := math.add(1, 2)
    point := math.Point{x: 3, y: 4}
    print(point.x + result)
}
```

Qualified references have exactly two components: `module_alias.member`.
The first component is an import alias and the second is a public top-level
declaration in that module. A name such as `math.geometry.Point` is not a
module-qualified name; import `math/geometry` with an alias such as
`geometry`, then refer to `geometry.Point`. Imports do not place declarations
into the importing file's unqualified namespace.

Module qualification ends at the public top-level declaration. If that
member is a type, subsequent selectors use the type's ordinary field, method,
or enum-variant rules. Thus `math.Point` names a module member, while
`math.Point.x` resolves `x` under the rules for `Point`, and
`math.Color.Red` resolves `Red` under the rules for `Color`. The module system
does not define type members.

## Visibility

Top-level declarations are public by default. A public declaration may be
referenced from another file in the same module or from an importing module.
A `private` top-level declaration is visible only in its declaring source
file. Files with the same package identifier do not share private visibility.
Field, method, and variant visibility rules are defined by the corresponding
type-system specifications and apply after the containing type is resolved.
Method receiver eligibility follows [Interfaces](interfaces.md). Since the
transitive import graph is one compilation unit, that rule applies across
modules in the graph; this specification adds no module-ownership restriction
for method declarations.

Importing a module does not expose that module's own imports. A declaration
must be referenced through the module in which it is declared; each source
file that uses it imports that module directly.

## Standard Library Modules

The standard library consists of modules made available by the active Ryo
toolchain. It is separate from the root module directory and is imported
explicitly through `std/...`. A standard library module uses the same import
alias, qualified-name, and public/private visibility rules as a local module.
Each imported standard library module is loaded at most once per compilation
unit, by its canonical import path. If the active toolchain does not provide
the requested module, compilation fails; the compiler does not fall back to a
local directory.

Standard library modules may import other standard library modules, but may
not import user-defined modules. They do not re-export their dependencies;
the importing source file must directly import every standard library module
whose declarations it uses. Standard library import edges participate in the
same cycle check as local module edges.

The standard library is distributed with, and versioned as part of, the Ryo
toolchain. Its public modules and APIs are defined by the standard library
specification. This module specification does not require a physical source
directory layout or separate compiled artifacts. Toolchain implementations
may use source files, compiler-supported implementations, or runtime support,
provided imported declarations obey the module's public interface.

Standard library APIs are distinct from language built-ins. Built-ins are
available without an import and are defined by the language specification;
standard library declarations are available through explicit module imports.
The standard library may use compiler or runtime facilities internally.

## Resolution and Cycles

The compiler loads the root module and recursively loads modules named by its
imports. Each imported module is loaded at most once per compilation unit,
identified by its resolved directory. All files in a
loaded module are parsed and checked together. A module has one shared
top-level declaration namespace across its files. Top-level declaration
names follow the language-wide collision rules: types, aliases, effects,
interfaces, and functions share one namespace and cannot be defined more than
once under the same name. The language currently has no top-level constant
declaration. Methods, fields, and enum variants belong to their containing
declarations, not the module-level namespace.

All files are parsed and their declarations collected before cross-file or
cross-module dependencies are checked. Declaration references therefore do
not depend on source-file order. The language defines no top-level executable
variable or constant initializer, so module loading does not execute source
declarations and has no initialization order.

The import graph has one node per resolved local module directory or
canonical standard library module path and one directed edge `A -> B` for
each import from module `A` to module `B`. A cycle exists
when a module is reachable from itself by one or more edges, including a
self-import. Any cycle is a compile-time error. For each cyclic strongly
connected component, the compiler emits one cycle diagnostic. Its import
chain starts at the component's lexicographically smallest normalized module
path and is the shortest cycle from that module, ending at the start module;
ties are broken by lexicographic order of the module-path sequence.
Inconsistent package identifiers among files in one module and duplicate
top-level declarations are compile-time errors.
Import path and alias errors are described in Imports and Path Resolution
Requirements.

In type and declaration-name contexts, the compiler resolves the first name
as an import alias in the source file where the reference occurs, then
resolves the following name as a public declaration in that module. Type
arguments and ordinary declaration checks apply after name resolution. A
qualified name that does not resolve, or that names a private declaration,
is a compile-time error.

In an expression such as `value.field`, the compiler first resolves `value`
using the precedence defined under Imports. If it resolves to an import
alias, the next name is the module's top-level declaration; otherwise
ordinary selector rules apply. A local declaration may therefore shadow an
import alias.

The externally observable result of compilation does not depend on filesystem
enumeration order. Diagnostics are ordered by the module's normalized
root-relative path in lexicographic UTF-8 byte order, filename in lexicographic
UTF-8 byte order, and source offset, in that order. The normalized module path
uses the spelling of the resolved directory entries, not the spelling of an
import that reached them. This does not constrain the compiler's internal
pass order.

## Compilation Commands

`build`, `compile`, `run`, and `test` all start from the supplied root module
and compile its transitive import closure. Unimported subdirectories do not
participate in the compilation unit.

The module system defines source organization and name resolution only. It
does not define package registries, external dependency lookup, version
selection, conditional compilation, or separate compiled module artifacts.
