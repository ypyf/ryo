# Ryo Modules

## Module Model

A module is a source directory. The project root directory defines the boundary
for project configuration and ordinary module imports. The source files directly
in that directory form the Root Module, whose `main` supplies the program entry
point. A local module imported by path is a subdirectory of the project root;
its directly contained source files form one module. Nested directories are
loaded only when imported.

### Compilation Units

A module, rather than an individual source file, is the fundamental unit of
compilation in Ryo. All eligible `.ryo` files directly contained in one module
directory are compiled together and share that module's top-level declaration
namespace. A subdirectory is a separate module and compilation unit. A compile
command includes the Root Module and each module in its transitive import
closure as separate module units; unimported modules are not compiled.

Type-owned methods are defined inside the declaration of their owner. All
files in the defining module can call its private methods.
An Interface-instance method may be declared by
the interface definition module or by the target type definition module. Each
instance block belongs to one authorized module. The compiler resolves owner
identities before collecting methods and validating instances. Duplicate
methods within an owner and overlapping interface instances are compile-time
errors. See [Interfaces](interfaces.md) for instance identity and overlap rules.
Effect implementations follow the ownership and overlap
requirements in [Effect System](effect-system.md#effect-implementations).

The optional command-line project directory selects the project root. Relative
paths resolve from the working directory; absolute paths are accepted. If the
argument is omitted, the working directory is the project root. The compiler
canonicalizes the selected directory before loading modules. Unlike import
paths, this argument is an ordinary filesystem path and may contain `..` or
names that are not module identifiers.

The compiler reads `ryo.toml` only from the selected project root; it does not
search parent directories or load configuration from imported modules. The
file must define a non-empty `name`; `version` is optional:

```toml
name = "my-project"
version = "0.1.0"
```

The file supplies project metadata and optional [native dependencies](#native-dependencies).
It does not declare modules or alter import resolution. If it is absent, the
compiler runs in standalone mode with the same project root and import rules.

Build outputs belong to the selected project, rather than to the process
working directory. Unless `--target-dir` is supplied, the compiler places final
executables in `target/debug` or `target/release` below the project root. Dev
and test builds use O0 with 256 codegen units by default. Release builds use O3
and split the LLVM module into 16 independently optimized codegen units, which
are processed in parallel. A project can set defaults in `ryo.toml`:

```toml
[profile.dev]
opt-level = 0
codegen-units = 256
debug = true
strip = "none"

[profile.test]
opt-level = 0
codegen-units = 256
debug = true
strip = "none"

[profile.release]
opt-level = 3
codegen-units = 16
debug = false
strip = "none"
```

`opt-level` accepts 0 through 3. `codegen-units` accepts 1 through 256. The
`build`, `compile`, and `run` commands select `dev` by default. `test` selects
the test profile. `--release` selects the release profile for any of these
commands. There is no `--debug` option. The corresponding CLI options override
profile settings. More units
can reduce compile time while limiting optimization across unit boundaries.

The `debug` and `strip` defaults are part of Ryo's profile contract. The `dev`,
`test`, and `release` profiles use the names and defaults shown above. The dev
and test artifact directory remains `target/debug`. `debug` accepts a
boolean. When enabled, the backend emits function names and source line tables
and records source calls for panic and error reports. Variable and type debug
information is not currently emitted. `strip` accepts `"none"`, `"debuginfo"`,
or `"symbols"`. `false` aliases `"none"` and `true` aliases `"symbols"`.
Both stripping modes discard generated debug information and disable source
call records. `"symbols"` also strips removable native symbols from the linked
executable. Exported ABI symbols needed by the target remain available.
These settings do not change the optimization level. Enabling `debug` adds
source-stack maintenance during normal execution, including when explicitly
enabled in the release profile. The default release profile has no such
maintenance. Explicit panic-site diagnostic text remains available independently
of debug information. `compile` retains object symbols required for linking.

Intermediate files are kept below the same mode directory and are further
separated by target triple and effective optimization level. Existing build
directories can be reused by a different project or after moving or renaming a
project. Each compilation replaces generated artifacts at its selected output
paths and preserves other files.
An explicit `--target-dir` selects a caller-managed shared build root.

The project name from `ryo.toml` is used for the default executable name. In
standalone mode, the project directory name is used instead. A module imported
by a project does not create a separate executable or build directory. To build
a nested directory independently, give it its own project configuration and
use it as the selected project root.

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

For `build`, `compile`, and `run`, the Root Module's files are merged for
declaration checking. The Root Module must contain exactly one entry function
named `main`. It must be a non-generic Ryo function with no receiver or
parameters and a unit result. The usual spelling is `func main()`. It may
declare a `uses` clause like any other function. The [process entry](effect-system.md#diagnostics-and-boundaries)
handles error effects that remain after applying that bound. A public `main`
function in any other module is an ordinary function and is referenced through
its module qualifier. If that module is selected as the Root Module, its
`main` function is the entry function for that invocation.

Compilation starts at the Root Module and checks its transitive imports.
The project root supplies the import base and path-security boundary.

## Imports

An import path is the decoded value of its string literal. A path whose first
component is `std` names a standard library module and must contain at least
one following component. Every other valid path names a local module
directory relative to the root module directory.

```ryo
import "math";
import "collections/vector" as vector;
import "std/io";
import "std/collections/hashmap";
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

An import path is a slash-separated sequence of components. Each component uses ASCII letters, digits, and underscores,
begins with a letter or underscore, and contains no Unicode characters.
Components are case-sensitive. A path has no leading or trailing slash,
`.` or `..` component, file extension, or platform-specific separator. The
compiler resolves ordinary imports relative to the project root, independently
of the importing file or module.

The `std/` prefix is reserved. A path whose first component is exactly `std`
must have at least one following component and resolves only as a standard
library path. Bare `std` is invalid as an import path. No local directory can
provide or shadow a `std/...` import. For physical modules, `std/` selects
the toolchain's standard library search root. The compiler resolves the
remaining components using the same directory rules as for ordinary imports.

The compiler does not case-fold import paths. On a case-insensitive file
system, differently cased paths that resolve to the same accessible
directory identify the same module; the compiler must not treat them as
distinct modules. On a case-sensitive file system, distinct directories
whose names differ only by case are distinct modules. If the file system
cannot represent two such directories, they cannot identify two distinct
modules in that compilation.

### Path Resolution Requirements

The compiler resolves a physical module relative to the selected search root.
It must not interpret an import as an absolute path, current-working-directory
path, drive path, network path, alternate data stream, or device path. The path grammar excludes the separators and syntax
used for these forms; implementations must not reinterpret a valid Ryo path
as one of them.

Before loading a module, the compiler normalizes the root-relative path and
verifies that the resolved directory remains beneath the search root.
No import may escape the root, including through symbolic links,
Windows reparse points or junctions, or other filesystem redirections.
Every path component below the root must be an ordinary directory entry, not
a symbolic link, reparse point, or special filesystem entry. The final entry
must be a directory. The compiler never appends `.ryo` to locate a module.
Source files loaded from it must be ordinary regular files. On Windows, reserved device names are not valid module path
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

The Root Module and every imported physical module must contain at least one
non-hidden regular `.ryo` source file.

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

An import qualifier names a module's namespace and cannot be used as a runtime
value. In the source tree above, `app/math/integer.ryo` can export a function
and a type.

```ryo
pub func add(a: i32, b: i32) i32 { return a + b; }
pub type Point struct { pub x: i32, pub y: i32 }
```

`app/main.ryo` uses the qualifiers `math` and `fmt` to access exported symbols.

```ryo
import "math";
import "std/fmt";

func main() {
    let result = math.add(1, 2);
    let point = math.Point{x: 3, y: 4};
    fmt.print("{}\n", point.x + result);
}
```

Running `ryo run ./app` prints `6`.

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

Top-level declarations are private by default. They are visible in every
source file of their declaring module. Prefix a declaration with `pub` to
allow other modules to reference it through qualified or named imports.
The root module's entry function needs no `pub` modifier.

Named structure fields, positional fields, type-owned methods, interface
methods, effect operations and error operations are independently private by
default.
Making a type public leaves its members private unless they also have `pub`.
Enum variants inherit the visibility of their enum.

```ryo
pub type Point struct { pub x: i32, pub y: i32 }
pub type Store effect { pub put(value: i32); reset(); }
```

Importers can construct `Point` and call `Store.put`. Only the declaring
module can call `Store.reset`. Visibility is checked when resolving a name.
Passing a private type as a generic argument does not expose its name to
the module defining the generic declaration.

Direct construction of a newtype from another module requires a public type
and public access to every positional field. Reading, writing or taking the
address of a field requires a public type and a public field at that index.

```ryo
type Local(pub i32) struct {}
pub type Opaque(i32) struct {
    pub func make(value: i32) Self { return Self(value); }
}
pub type Open(pub i32) struct {}
pub type Mixed(pub i32, bool) struct {}
```

Importers cannot name `Local`. They can call `Opaque.make(1)` and use
`Opaque` in signatures, but cannot construct `Opaque(1)` or select its field.
They can construct `Open(1)` and access `open[0]`. Given a `Mixed` value,
they can access `mixed[0]` only. The private second field prevents direct
construction.

Method ownership and signatures follow [Interfaces](interfaces.md).

Interface instances inherit visibility from the interface and target type.
Effect instances inherit visibility from their effect and target declarations.
Private interface methods and effect operations are accessible only within
their defining module. Their implementations are restricted to target types
defined in that module. Public implementations in the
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
If the active toolchain does not provide the requested module, compilation
fails without searching local directories.

Standard library modules may import other standard library modules, but may
not import user-defined modules. They do not re-export their dependencies;
the importing source file must directly import every standard library module
whose declarations it uses. Standard library import edges participate in the
same cycle check as local module edges.

The standard library is distributed with, and versioned as part of, the Ryo
toolchain. Its public modules and APIs are defined by the standard library
specification. For example, `std/collections/hashmap` resolves to the
`collections/hashmap/` directory beneath the standard library search root.
The files `fmt/fmt.ryo` and `fmt/float.ryo` both belong to `std/fmt`.
The latter file does not make `std/fmt/float` importable.
The compiler supplies [`std/sys` as a virtual module](#conditional-and-virtual-modules).

Language built-ins are available without an import and are defined by the
language specification. Standard library declarations are imported explicitly
through `std/...` and are defined in [Standard Library](standard-library.md).
The standard library may use compiler or runtime facilities internally.

## Resolution and Cycles

The compiler constructs the dependency graph from the Root Module and the
module paths named by its symbol-import declarations. Each physical module
has one node per resolved directory. Equal relative paths under different
search roots identify distinct modules. The virtual module `std/sys` has
its own identity. All files in a dependency node are parsed and checked
together. A module has one shared
top-level declaration namespace across its files. Top-level declaration
names follow the language-wide collision rules: types, aliases, effects,
interfaces, functions, `var` and `let` declarations, and `const` bindings share one namespace
and cannot be defined more than once under the same name. Methods, fields, and
enum variants belong to their containing declarations, not the module-level
namespace.

All files are parsed and their declarations collected before cross-file or
cross-module dependencies are checked. Declaration references therefore do
not depend on source-file order. Module-level `const` initializers are evaluated
at compile time under [Constants](constants.md#compile-time-value-bindings).
Public `const` bindings support qualified and named imports, which preserve their
constant values and typed or untyped status. Public `var` and `let` declarations also
support both import forms; every reference denotes the original global storage
location. A `let` location remains read-only through either import form.
Writes to a `var` through either spelling are visible through the other.
Module loading does not execute source declarations. Runtime initialization of
module-level `var` and `let` declarations follows
[Global variables](semantic.md#global-variables).

Module dependencies are separate from symbol imports. The dependency graph has
one deduplicated directed edge `A -> B` when any symbol-import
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
ryo build [project-directory] [-o output]
ryo compile [project-directory] [-o output.o]
ryo compile [project-directory] --emit=llvm-ir [-o output.ll]
ryo run [project-directory] [-- program-arguments]
ryo test [project-directory]
```

`build` links an executable; `compile` emits a target object file or, with
`--emit=llvm-ir`, verified LLVM IR without compiling or linking the runtime.
`run` builds and executes the program, passing arguments after `--` to it.
`test` runs the test units defined in [Testing](testing.md). The `-o` option
sets the output path. `--target-dir=<path>` selects the root directory for
compiler-generated target artifacts; relative paths are resolved from the
command's working directory. `--emit=llvm-ir` is valid with `compile` and
`test`.

For `build`, `compile`, `run`, and `test`, the optional directory argument
selects the project root under the [module model](#module-model). Every ordinary
import resolves from that root, including imports written inside dependencies.
The `std/...` namespace continues to use the compiler's standard library.

For example, `ryo run ./server` reads `server/ryo.toml` if present, compiles the
Root Module in `server/`, and resolves `import "shared"` to `server/shared/`.
Running `ryo run` from inside `server/` selects the same configuration and module
graph. If `server` is instead imported by another project, its `main` is an
ordinary function and its imports resolve from that project's root. Configuration
inside imported modules does not create nested project roots. Unimported
subdirectories do not participate in the compilation unit.

Selecting a project directory does not change the process working directory.
Explicit command-line output, target, and native input paths retain their
working-directory-relative interpretation. Relative paths in `ryo.toml` resolve
from the selected project root.

The module system defines source organization and name resolution. Native
project tables separately list compile and link inputs; the compiler does not
define package registries, automatic dependency lookup, version selection,
or separate compiled Ryo module artifacts.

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

## Conditional and virtual modules

Module-level `if` branches contribute imports and declarations only
when selected. The compiler evaluates their conditions with the semantic
constant evaluator before loading newly selected imports. Inactive imports
have no filesystem requirements and introduce no module dependency edges.
Each round indexes the available names and resolves the dependencies of
reached conditions on demand. Selected branches can supply imports or
declarations needed by other conditions in the next round. Full semantic
checking begins after selection. See the
[selection rules](semantic.md#conditional-branches).

`std/sys` is a reserved virtual standard module supplied by the compiler.
`std/target` is a physical standard module containing target identifier enums.
Their interfaces are specified in
[Conditional Compilation](conditional-compilation.md).
