# 7zqt

A Linux-oriented Qt file manager with a 7-Zip-style interface. Archive
operations call the checked-in 7-Zip archive handlers directly through their
in-process `IInArchive` and `IOutArchive` interfaces. The 7-Zip archive core is
linked statically into the application.

## Build

```sh
cmake -S . -B build
cmake --build build
```

## Why you should use it?

Unlike some other archive managers, this is not a frontend to 7z or another
console utility. Thus you can browse archive contents and even the contents
of inner archives instantly (just like the original 7-Zip allows to do).
I've found this useful to me. So it might be useful for someone else.
