# Ryo Modules

## Module Model

A module is a source directory. The Root Module defines the directory boundary
for resolving the program's module imports. The Entry Module selects which
module supplies the program entry point. By default, the Entry Module is the
Root Module; a compiler command may select a different Entry Module beneath
the Root Module. A module imported by path is a subdirectory of the Root
Module; its directly contained source files form one module. Nested
directories are loaded only when imported.

### Compilation Units

A module, rather than an individual source file, is the fundamental unit of
compilation in Ryo. All eligible `.ryo` files directly contained in one module
directory are compiled together and share that module's top-level declaration
namespace. A subdirectory is a separate module and compilation unit. A compile
command includes the Entry Module and each module in its transitive import
closure as separate module units; unimported modules are not compiled.

A source-defined type and its Type-owned method declarations belong to the
same module, but may be in different source files. The module that defines the
type authorizes those methods. An Interface-instance method may be declared by
the interface definition module or by the target type definition module. Each
instance block belongs to one authorized module. The compiler resolves owner
identities before collecting methods and validating instances. Duplicate
methods within an owner and overlapping interface instances are compile-time
errors. See [Interfaces](interfaces.md) for instance identity and overlap rules.
Explicit `effect E for T` implementations follow the ownership and overlap
requirements in [Effect System](effect-system.md#effect-implementations).

The Root Module is the current working directory and is also the import root.
The compiler does not search parent directories for project configuration. If
the Root Module contains `ryo.toml`, that file supplies project metadata and
must define a non-empty `name`; `version` is optional. The compiler recognizes
these assignments:

```toml
name = "my-project"
version = "0.1.0"
```

The compiler recognizes string assignments for `name` and `version`. Other
lines and fields are ignored. The file does not declare modules or alter
import resolution. If `ryo.toml` is absent, the compiler runs in standalone
mode: the current working directory remains the Root Module, and no project
metadata or project-level configuration is required. The Entry Module
argument is a directory path relative to the Root Module; when omitted, the
Root Module is the Entry Module.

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

`"math"` resolves to the `app/math` module, and
`"collections/vector"` resolves to `app/collections/vector`.

Module identity is determined by its directory, not by a declaration in its
source files. The files directly contained in one module directory share one
top-level declaration namespace.

Each source file declares its own imports. A qualified alias or named binding is
available only in the file that declares that import. There are no implicit
imports, wildcard imports, or re-exports.

For `build`, `compile`, and `run`, the Entry Module's files are merged for
declaration checking. The Entry Module must contain exactly one entry function
with the exact signature `func main()`:
no receiver, parameters, explicit result type, or `uses` clause. This includes
an explicit empty clause such as `uses []`. The entry cannot propagate effects;
effects used by its body must be handled within the entry body. A `main`
function in any other module is an ordinary function and is referenced through
its module qualifier. If that module is selected as the Entry Module, its
`main` function is the entry function for that invocation.

Compilation starts at the Entry Module and checks the modules referenced by
its transitive import paths. The Root Module supplies the import base and
path-security boundary; it joins the compilation graph when it is the Entry
Module or is referenced by a module in that graph.

## Imports

An import path is the decoded value of its string literal. A path whose first
component is `std` names a standard library module and must contain at least
one following component. Every other valid path names a local module
directory relative to the root module directory.

```ryo
import "math";
import "collections/vector" as vector;
import "std/io";
import "std/collections/vector";
import { Result } from "std/result";
import { Vec as Buffer } from "std/vec";
import { Option.Some } from "std/option";
```

The first four declarations bind module qualifiers. The remaining declarations
bind exported symbols directly: `Result`, `Buffer`, and `Some`. A named import
does not introduce a module qualifier. Each import declaration independently
adds its qualifier or symbol bindings to the source file; the module path also
contributes a reference to dependency-graph construction.

Without `as`, a named import uses the final path component as its local name.
Thus `import { Result.Ok } from "std/result"` and
`import { Result.Ok as Ok } from "std/result"` bind the same symbol under the
same name. Module identity and dependency deduplication are computed separately
from these local bindings.

An ordinary local import path is a slash-separated sequence of path
components. Each component uses ASCII letters, digits, and underscores,
begins with a letter or underscore, and contains no Unicode characters.
Components are case-sensitive. A local path has no leading or trailing slash,
`.` or `..` component, file extension, or platform-specific separator. The
compiler resolves it to a descendant directory of the root, never relative to
the importing file or module.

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
distinct identities. Cycle detection and dependency deduplication operate on
resolved module identity, so alternate spellings of the same directory cannot
evade dependency-graph checks. Symbol-import declarations remain independent
even when they resolve to the same module.

The compiler recognizes only filenames with the lowercase `.ryo` extension.
A source file is hidden when its filename begins with `.`. Hidden files are
excluded. Eligible source filenames must be valid UTF-8. Only regular files
directly contained in the module directory are loaded; the compiler does not
recursively scan subdirectories. A subdirectory becomes a module only when
imported. These rules do not use platform-specific hidden-file attributes.

The Entry Module and every imported module must contain at least one
non-hidden regular `.ryo` source file. The Root Module may contain no source
files when a different Entry Module is selected.

For a qualified import, the optional alias is the module qualifier. Without an
alias, the final path component is the qualifier. A qualified alias conflicts
with another binding in the same file only when the bindings have different
declaration meanings; repeated bindings for the same resolved module and
qualifier are equivalent. Import aliases form a file-level namespace separate
from the module's
shared top-level declaration namespace, so an alias may have the same spelling
as a top-level declaration. In expression contexts, local declarations take
precedence over named-import bindings, which take precedence over import
aliases, which take precedence over module-level declarations when resolving
the first name of a selector. In type and
declaration-name contexts, an explicit qualified name resolves its first
component as an import alias. A local declaration in any nested lexical scope
may shadow an import alias under ordinary lexical-scope rules; separate scopes
may independently shadow the same alias.

A named-import item selects an exported module symbol or an importable public
member of an exported type or effect, such as an enum variant or an effect
operation. Its local name resolves to that selected symbol in each valid
context, including type, call, construction, `switch`, and `if case` contexts.
The path components before the final component identify the member owner during
import resolution; they do not create local bindings. Enum variants and effect
operations may therefore be introduced directly, while the owning type or
effect remains a separate binding.

Type-owned and Interface-instance methods belong to their respective owners
and are not named-import targets. Calls select them through ordinary method
lookup using an explicit owner or a receiver, subject to visibility and
interface-instance availability. Effect implementation blocks and their
`func` or `control` members are not named-import targets. Handler selection
uses visible explicit implementations for the effect and target type. Importing
a public receiver type introduces its type binding; implementation visibility
is governed separately by the rules below.

For example, `import { Option.Some } from "std/option"` binds `Some` for
construction and patterns as the variant declared by `option.Option`. Imports
are file-local and do not re-export symbols or the source module's imports.
Lexical declarations take precedence over imported names, which take precedence
over declarations in the importing module and the core environment.

A named import declaration may list several items, and qualified or named
imports may be repeated any number of times. Repeated imports with the same
local name and symbol resolve to one binding; a local name that selects
different symbols is a compile-time error. The compiler resolves import paths
to canonical module identities, merges repeated identities into one dependency
node, and checks cycles in that graph. Aliases and repeated symbol bindings do
not change module identity.

An import qualifier is a namespace, not a runtime value. A module's exported
symbols are referenced through that qualifier:

```ryo
import "math";

func main() {
    result := math.add(1, 2);
    point := math.Point{x: 3, y: 4};
    print(point.x + result);
}
```

Qualified references start with `module_alias.member`. The first component is
an import alias and the next component selects an exported symbol within that
module. Further components use ordinary member lookup. A name such as
`math.geometry.Point` is not a module-qualified name; import
`math/geometry` with an alias such as `geometry`, then refer to
`geometry.Point`. A named import supplies another local spelling for the same
resolved symbol; it does not create a new declaration or alter the symbol's
member semantics.

The module qualifier selects the first exported symbol. If that symbol is a
type, subsequent selectors use the type's ordinary field, method, or
enum-variant rules. Thus `math.Point` names a module symbol, while
`math.Point.x` resolves `x` under the rules for `Point`, and
`math.Color.Red` resolves `Red` under the rules for `Color`.

## Visibility

Top-level declarations are public by default. A public declaration may be
referenced from another file in the same module or from an importing module.
A `private` top-level declaration is visible throughout its declaring module,
including from other source files in that module, but not from other modules.
A `private` field or method is likewise visible throughout its declaring
module and inaccessible from other modules. Enum variants cannot be declared
`private`; the visibility of an enum declaration governs access to its
variants. Visibility of a member is checked after its containing type is
resolved.
Method ownership and signatures follow [Interfaces](interfaces.md).

An effect implementation is public by default; `private effect E for T` makes
it available only within its declaring module. Public implementations in the
compilation's module dependency graph participate in handler selection when
their effect and target identities match. An import binds names independently
of this implementation lookup. The effect and target names in an implementation
header obey ordinary name resolution and visibility rules.

Importing a module does not expose that module's own imports. A symbol must be
imported directly from the module in which it is declared; each source file
that uses it declares either a qualified or named import for that module.

## Standard Library Modules

The standard library consists of modules made available by the active Ryo
toolchain. It is separate from the root module directory and is imported
explicitly through `std/...`. A standard library module uses the same qualified
and named import, declaration lookup, and public/private visibility rules as a
local module.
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
provided imported symbols obey the module's public interface.

Language built-ins are available without an import and are defined by the
language specification. Standard library declarations are imported explicitly
through `std/...` and are defined in [Standard Library](standard-library.md).
The standard library may use compiler or runtime facilities internally.

## Resolution and Cycles

The compiler constructs the dependency graph from the Entry Module and the
module paths named by its symbol-import declarations. The Root Module is not
added solely because it defines the import boundary. Each dependency node is
identified by its resolved directory or canonical standard-library path, and
equal nodes are merged. All files in a dependency node are parsed and checked
together. A module has one shared
top-level declaration namespace across its files. Top-level declaration
names follow the language-wide collision rules: types, aliases, effects,
interfaces, functions, `var` declarations, and `const` bindings share one namespace
and cannot be defined more than once under the same name. Methods, fields, and
enum variants belong to their containing declarations, not the module-level
namespace.

All files are parsed and their declarations collected before cross-file or
cross-module dependencies are checked. Declaration references therefore do
not depend on source-file order. Module-level `const` initializers are evaluated
at compile time under [Constants](constants.md#compile-time-value-bindings).
Public `const` bindings support qualified and named imports, which preserve their
constant values and typed or untyped status. Public `var` declarations also
support both import forms; every reference denotes the original global storage
location, so writes through either spelling are visible through the other.
Module loading does not execute source declarations. Runtime initialization of
module-level `var` declarations follows
[Global variables](semantic.md#global-variables).

Module dependencies are separate from symbol imports. The dependency graph has
one node per resolved local module directory or canonical standard library
module path and one deduplicated directed edge `A -> B` when any symbol-import
declaration in module `A` names module `B`. A cycle exists
when a module is reachable from itself by one or more edges, including a
self-import. Any cycle is a compile-time error. For each cyclic strongly
connected component, the compiler emits one cycle diagnostic. Its import
chain starts at the component's lexicographically smallest normalized module
path and is the shortest cycle from that module, ending at the start module;
ties are broken by lexicographic order of the module-path sequence.
Duplicate top-level declarations are compile-time errors.
Import path and alias errors are described in Imports and Path Resolution
Requirements.

In type and declaration-name contexts, an explicit qualified name resolves the
first name as a qualified import alias in the source file where the reference
occurs, then resolves the following name as an exported module symbol. Later
selectors use ordinary member lookup. An unqualified name first checks lexical
declarations, then named-import bindings, then declarations in the importing
module, and finally the core environment. Type arguments and ordinary
declaration checks apply after name resolution. A name that does not resolve,
or that names a private declaration, is a compile-time error.

In an expression such as `value.field`, the compiler first resolves `value`
using lexical declarations, named-import bindings, qualified import aliases,
module declarations, and the core environment, in that order. If it resolves to
a qualified import alias, the next name selects an exported module symbol. If
it resolves to a named-import binding, the selector follows the selected
symbol's ordinary rules, such as enum-variant selection or a type-owned method.
Otherwise ordinary value selector rules apply. A local
declaration may therefore shadow either kind of import binding.

The externally observable result of compilation does not depend on filesystem
enumeration order. Diagnostics are ordered by the module's normalized
root-relative path in lexicographic UTF-8 byte order, filename in lexicographic
UTF-8 byte order, and source offset, in that order. The normalized module path
uses the spelling of the resolved directory entries, not the spelling of an
import that reached them. This does not constrain the compiler's internal
pass order.

## Compilation Commands

The command forms are:

```text
ryo build [entry-module] [-o output]
ryo compile [entry-module] [-o output.o]
ryo compile [entry-module] --emit=llvm-ir [-o output.ll]
ryo run [entry-module] [-- program-arguments]
ryo test [entry-module]
```

`build` links an executable; `compile` emits a target object file or, with
`--emit=llvm-ir`, verified LLVM IR without compiling or linking the runtime.
`run` builds and executes the program, passing arguments after `--` to it.
`test` runs the test units defined in [Testing](testing.md). The `-o` option
sets the output path. `--target-dir=<path>` selects the root directory for
compiler-generated target artifacts; relative paths are resolved from the
command's working directory. `--emit=llvm-ir` is valid with `compile` and
`test`.

For `build`, `compile`, `run`, and `test`, the current working directory is
the Root Module. `ryo.toml` is optional; without it, the compiler uses
standalone mode. An optional Entry Module path selects a module beneath the
Root Module; if omitted, the Root Module is also the Entry Module. The Entry
Module path is interpreted relative to the Root Module. Every import path is
also resolved from the Root Module, regardless of the directory containing
the importing file or the Entry Module.

For example, when the working directory is the project directory,
`ryo run ./server` selects `server` as the Entry Module. The project directory
remains the Root Module, and imports from `server` and its dependencies resolve
from that directory. If `server` is imported while compiling the project root
as Entry Module, `server.main` is an ordinary function and is not used as the
entry point. Unimported subdirectories do not participate in the compilation
unit.

The module system defines source organization and name resolution. Native
project tables separately list compile and link inputs; the compiler does not
define package registries, automatic dependency lookup, version selection,
conditional compilation, or separate compiled Ryo module artifacts.

## Native dependencies

Executable builds may compile C11 sources with `--c-source=path`, add individual
object files with `--object=path`, and link prebuilt library files from project
`library_files` entries or libraries with `-Lpath -lname` or
Apple frameworks with `--framework=Name`. `-Ipath` supplies C header search
paths. These options are repeatable and use the invocation directory for
relative paths; they do not introduce Ryo modules. `compile` emits only the Ryo
object/IR and does not process native inputs. Target, sysroot and optimization
settings are shared with C compilation. The project may declare these inputs
under `[native.NAME]` tables:

```toml
[native.raylib]
include_dirs = ["/opt/homebrew/include"]
library_dirs = ["/opt/homebrew/lib"]
libraries = ["raylib"]
objects = ["native/extra.o"]
library_files = ["native/libhelper.a", "native/libgraphics.dylib"]
c_args = ["-DUSE_FEATURE=1"]
link_args = ["-Wl,-rpath,@loader_path"]
```

`objects` contains individual compiled object files. `library_files` contains
prebuilt static or dynamic library files and is passed to the linker by path;
it is separate from `objects` so archives and shared libraries are not confused
with single object files. Supported fields are `sources`, `objects`,
`library_files`, `include_dirs`, `library_dirs`, `c_args`, `link_args`,
`libraries`, and `frameworks`; each is an array of strings. Relative paths are
resolved against the project root, while absolute paths are accepted. This
project-file rule applies to all path-valued fields. Command-line paths instead
resolve against the command's working directory. Libraries
and frameworks are passed directly to the platform linker in declaration order.
`c_args` are passed to C source compilation; `link_args` are passed only to the
final link command. ABI-changing options that alter scalar representations,
alignment, record layout or calling conventions are unsupported unless the
selected Ryo ABI profile explicitly accounts for them.
These fields describe native inputs; they do not select or invoke a discovery
tool. `pkg_config` and `link` are not supported fields. Use command-line linker
options or explicit project arrays instead. There is no automatic discovery,
version resolution, or package download. See
[C Interoperability](c-interop.md#declarations-and-linking).
