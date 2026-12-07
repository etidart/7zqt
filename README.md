# 7zqt

A Linux-oriented Qt file manager with a 7-Zip-style interface. Archive
operations call the checked-in 7-Zip archive handlers directly through their
in-process `IInArchive` and `IOutArchive` interfaces. The 7-Zip archive core is
linked statically into the application; it does not load a `7z.so` plugin or
launch the `7z` command-line tool.

## Source layout

- `src/ui/` contains the window, navigation, archive workflows, filesystem
  actions, and small UI helpers in separate files
- `src/archive/` contains the public backend API and separate stream, archive,
  extraction, and update implementation modules
- `tests/` contains backend integration tests

## Requirements

- Qt 6.9 or newer
- CMake 3.16 or newer
- GNU make, a C++ compiler, and the normal Linux build dependencies required by
  the checked-in 7-Zip source

## Build

```sh
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

## Run

```sh
./build/7zqt
```

## Features

- Browse local folders, show hidden files, sort file details, and open files
  with the desktop's default application
- Browse archive contents and navigate folders inside archives using the
  linked 7-Zip archive handlers
- Create, extract, test, and update archives in-process; archive formats and
  create support are determined by the handlers built into `Format7zF`
- Copy, move, rename, and trash local files and folders; create folders; view
  properties
- Cancellable archive operations with progress and persistent window/folder
  settings
- Refuse extraction of absolute/traversal/link entries, prevent writing
  through existing symlink paths, and skip existing extraction targets

The upstream Win32 window/control implementation is not built on Linux. Qt
provides the file-manager UI and native filesystem browsing, while the
upstream 7-Zip Linux build supplies archive handlers, codecs, and update logic.
Windows shell integrations, plugin registration, language packs, advanced
settings pages, password prompts/encrypted archive workflows, nested archive
browsing, and the two-panel layout remain outside this port.
