# Piggle

Piggle is a standalone implementation of the pseudo-filesystem, file watcher,
and archive manager used by the Cryptic engine. It combines loose directories,
PIGG v2 archives, and HOGG v10 archives into an ordered virtual file tree.

The library exists to make those storage formats usable through one explicit,
portable interface. It supports whole-file and streaming I/O, archive creation,
ordered overlays, and caller-polled change reporting through a C11 API with a
procedural C++17 interface.

## Quickstart

Piggle requires CMake 3.24 or newer, C11 and C++17 compilers, and a build tool
supported by CMake. Piggle prefers an installed zlib-ng 2.3.3 or compatible
newer version in native API mode. If none is found, CPM fetches the pinned
compression dependency during the first configure.

From the repository root, configure and build Piggle:

```sh
cmake --preset default
cmake --build --preset default --parallel
```

To use Piggle from another CMake project, add it as a subdirectory and link the
exported target:

```cmake
add_subdirectory(path/to/piggle)
target_link_libraries(my_app PRIVATE piggle::piggle)
```

Include `<piggle/piggle.h>` from C or `<piggle/piggle.hpp>` from C++. A basic C
workflow opens one context and source, reads a named logical file, then releases
owned handles through their addresses:

```c
pg_context *context = NULL;
pg_source *source = NULL;
unsigned char bytes[4096];
size_t size = 0;

pg_context_open(&context, error);
pg_source_open(context, "assets.pigg", NULL, &source, error);
pg_source_read_all(source, "textures/icon.dds",
		bytes, sizeof(bytes), &size, error);
pg_source_close(&source, error);
pg_context_close(&context, error);
```

This excerpt shows the ownership sequence only. Applications should check every
returned `pg_status`, preserve the primary diagnostic while cleaning up, and use
`pg_source_read_all_alloc` with an explicit size limit when the content size is
unknown.

## Install the CLI and library

From the repository root, build and install both the `piggle` command and the
library without test dependencies:

```sh
cmake --preset no-tests
cmake --build --preset no-tests --parallel
cmake --install build/no-tests --config Debug
```

The shared presets install to `$HOME/.local` by default. The command goes in
`bin`, public headers in `include/piggle`, and the library and CMake package
files under the platform's library directory (usually `lib` or `lib64`).
Dependency files are not installed by default. The static library requires
a separate zlib-ng installation when linking applications. Put its prefix
on `CMAKE_PREFIX_PATH` when configuring Piggle and those applications.
The CLI links fetched zlib-ng statically and needs no separate zlib-ng
installation to run.

To explicitly install the fetched zlib-ng library, headers, and CMake package
alongside Piggle instead, use the `bundled` preset:

```sh
cmake --preset bundled
cmake --build --preset bundled --parallel
cmake --install build/bundled --config Debug
```

This preset enables `PIGGLE_INSTALL_DEPENDENCIES`, which defaults to `OFF`.
It installs zlib-ng as a separate package; it does not merge it into the
Piggle static library. Use a dedicated prefix to keep the bundle separate
from other installations. Builds using an existing shared zlib-ng library
require that library to be available at runtime.

Add `$HOME/.local/bin` to your `PATH`, then check the installed command:

```sh
export PATH="$HOME/.local/bin:$PATH"
piggle --version
piggle --help
```

To install elsewhere, pass `--prefix /path/to/prefix` to `cmake --install`.
For build-time install settings, or a library-only build with
`PIGGLE_BUILD_CLI` set to `OFF`, use an ignored `CMakeUserPresets.json` as
described in the [testing guide](docs/testing.md#local-customization).

The commands above install a static Debug library. For an optimized build,
use the `release` configure and build presets, then install with
`cmake --install build/release --config Release`. For a shared library, use
the `shared` presets and `cmake --install build/shared --config Debug`.
Both presets require the acceptance-test prerequisites described below.

To use the installed library in another CMake project:

```cmake
find_package(piggle CONFIG REQUIRED)
target_link_libraries(my_app PRIVATE piggle::piggle)
```

Configure that project with the installation prefix on CMake's search path:

```sh
cmake -S /path/to/my_app -B /path/to/my_app/build \
  -DCMAKE_PREFIX_PATH="$HOME/.local"
```

Replace `$HOME/.local` if you installed elsewhere. If zlib-ng is in a separate
prefix, use `-DCMAKE_PREFIX_PATH="$HOME/.local;/path/to/zlib-ng"` instead.
Shared Piggle packages built with fetched, static zlib-ng do not require
zlib-ng's CMake package for consumers. The imported target supplies
the public include paths and required link dependencies; include
`<piggle/piggle.h>` from C or `<piggle/piggle.hpp>` from C++.

## Check and salvage HOGG archives

```sh
piggle check game.hogg
piggle salvage game.hogg recovered.hogg
piggle recover game.hogg
piggle mark-free game.hogg data/bad.bin
```

`check` reports damaged or unverified entries and pending recovery without
changing the archive. It exits with status 1 when it finds damage,
unverified content, or a pending redo. `salvage` writes verified named
entries to a separate HOGG and reports omissions. A partial salvage also
exits with status 1 and identifies the published output.

`recover` completes a pending journal or batch redo in place. Keep an archive
with pending batch recovery beside its `.piggle-redo` file and exclude other
HOGG tools until recovery finishes. `mark-free` removes the named slot after
the writable archive confirms a payload checksum or codec error. It leaves
shared payload bytes and EA records intact.

`check`, `salvage`, and `mark-free` default to logical payload checksums. Add
`--checksum-domain stored` for archives whose checksums cover the stored
payload representation. Use the archive's actual profile when freeing a slot.

## Build and test

The default top-level build includes the command-line tool and tests. Run the
complete test suite from the repository root:

```sh
cmake --preset default
cmake --build --preset default --parallel
ctest --preset default
```

The default suite uses Google Test. The acceptance suite uses Ruby Cucumber
and a native Cucumber-Cpp wire server:

```sh
bundle install
cmake --preset acceptance
cmake --build --preset acceptance --parallel
ctest --preset acceptance
```

Use `release` for optimized unit and acceptance tests, `shared` for a shared
library, or `no-tests` to omit all test infrastructure. The
[testing guide](docs/testing.md) describes the suite switches, prerequisites,
and ignored `CMakeUserPresets.json` customization. `PIGGLE_BUILD_CLI` controls
the command-line tool; it defaults to off when included as a subdirectory.

## Documentation

- [API contract](docs/api.md)
- [API design rationale and influences](docs/design.md)
- [Testing](docs/testing.md)
- [PIGG v2 format](docs/pigg-v2-format.md)
- [HOGG v10 format](docs/hogg-v10-format.md)

See [CONTRIBUTING.md](CONTRIBUTING.md) for code style, commit guidelines, and
dependency policy.

Accepted pre-encoded objects can be transferred with
`PG_READ_STORED_UNCHECKED` and `pg_writer_open_archive_builder_stored`.
These explicit operations preserve stored bytes and supplied archive checksums
without payload decoding or hashing. See [the API contract](docs/api.md).
