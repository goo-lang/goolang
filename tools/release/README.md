# The Goo toolchain

This package holds the Goo compiler, its runtime and its standard library.

## What it needs

- Linux on x86-64 with glibc 2.38 or later, for example Ubuntu 24.04 or Debian 13.
- A C compiler that links programs. `goo` runs `gcc`. A different one works with
  `--linker`, for example `--linker clang`.

## Try it

Extract the archive anywhere and go into the new directory. The compiler finds its
library from its own place, so no other variable and no installation is necessary.

    export PATH="$PWD/bin:$PATH"

    cat > hello.goo <<'EOF'
    package main

    import "fmt"

    func main() {
        fmt.Println("hello")
    }
    EOF

    goo run hello.goo

`goo help` shows the other commands.

## Check the download

The `.sha256` file beside the archive holds its hash. Compare it with the output of
`sha256sum` for the archive.

## Licences

`LICENSE` is the licence of Goo. `licenses/README.md` names the other software in
this package, and `licenses/` holds each licence text.
