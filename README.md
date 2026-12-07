<p align="center"><img src="echo-logo.svg" width="120" alt="Echo logo"></p>

# Echo Programming Language

[![Tests Status](https://github.com/echolang/echo/actions/workflows/cmake-tests.yml/badge.svg)](https://github.com/echolang/echo/actions/workflows/cmake-tests.yml)

**A language for people who want speed without the ceremony.**

Echo reads like PHP, compiles through LLVM to one native binary, and keeps up with Rust in my benchmarks. I wanted code that organises like a C#/Java/PHP project and runs like C++, without the bookkeeping of C++ or the ceremony of Rust:

- One native binary, no garbage collector, no runtime to ship: reference counting and allocation are compiled in
- Fully type safe: every value has one static type, nothing is guessed at runtime
- Structs are values, classes are reference counted for you
- Generics compile to a real function per type, no dispatch
- Explicit error handling, no exceptions, no stack unwinding
- Laws: claims about your code that the compiler proves for every input

## A program

A file is a program. No `main`, no class, no imports.

```echo
echo "Hello, Echo!";
```

```bash
echoc run hello.eco
```

```
Hello, Echo!
```

A longer one, dialing a gate:

```echo
enum Lock
{
    case milkyWay(int32 $chevrons);
    case pegasus(int32 $chevrons);
}

enum DialError
{
    case incomplete;
    case irisClosed;
}

function dial(const string& $address) : result<Lock, DialError>
{
    if ($address->empty()) {
        return .error(.incomplete);
    }

    if ($address == 'earth') {
        return .error(.irisClosed);
    }

    if ($address == 'atlantis') {
        return .ok(.pegasus(8));
    }

    return .ok(.milkyWay(7));
}

function report(const string& $address) : void
{
    Lock $gate = guard dial($address) else ($why) {
        echo match ($why) {
            .incomplete => 'not enough glyphs',
            .irisClosed => 'iris is closed',
        };
        return;
    };

    echo match ($gate) {
        .milkyWay($n) => "{$address}, {$n} chevrons, Milky Way",
        .pegasus($n) => "{$address}, {$n} chevrons, Pegasus",
    };
}

report('atlantis');
report('abydos');
report('earth');
```

```
atlantis, 8 chevrons, Pegasus
abydos, 7 chevrons, Milky Way
iris is closed
```

Enums with payloads, a `result`, `guard ... else`, string interpolation and two `match`es that have to cover every case. Delete the `.irisClosed` arm and it doesn't compile.

## How fast

Thirty-eight benchmarks, each written in Echo, Rust and Go. All three have to print the same checksum before anything is timed, so nobody wins by letting the optimizer delete the loop.

Echo's time divided by theirs, geometric mean (below 1 means Echo is faster):

- Rust (release, fat LTO, `target-cpu=native`): 0.91x
- Go (plain `go build`): 0.56x

Echo built with `echoc build --optimize whole --target-cpu native`, on one Apple M5 Max, 2 December 2026. The harness isn't published yet, so this is my measurement, not yours.

## Laws

A test checks one input and hopes the other four billion behave the same way. A law is the claim for all of them, and the compiler checks it.

Here's a function you've written a hundred times:

```echo
function abs(int32 $x) : int32
{
    if ($x < 0) {
        return -$x;
    }

    return $x;
}
```

Write down the one thing it promises:

```echo
law abs::never_negative(int32 $x) => abs($x) >= 0;
```

`echoc prove` refuses to compile it:

```
[error] LawRefuted  math.eco:10:5

  The law 'abs::never_negative' is false.

  10 | law abs::never_negative(int32 $x) => abs($x) >= 0;
     :     ^^^

  note: it fails for $x = -2147483648
```

An `int32` goes down to `-2147483648` but only up to `2147483647`, so `-$x` on the smallest value wraps back to itself and `abs` returns a negative number. Nothing ran to find that: the prover read the body as a formula over every input and named the one that breaks it. A unit test with `abs(-5)` would have passed forever.

Return a type wide enough for the answer, and the same law goes through:

```echo
function abs(int32 $x) : int64
{
    if ($x < 0) {
        return -($x as int64);
    }

    return $x;
}
```

```
$ echoc prove
proven  main/math.eco::abs::never_negative
1 law proven
```

How it works:

- You get one of three answers: proven, false (with the values that break it), or stuck
- Stuck means you write a short proof, and the compiler checks it
- Every "proven" comes from `echo-checker`, a small kernel whose own soundness is proven in Lean
- `echoc test --prove` checks your laws too, before the tests run

More on [Laws](https://echoc.dev/language/laws).

## Under the syntax

| | |
|---|---|
| Structs | Values. Assigning one copies it. You call the type, there is no `new` |
| Classes | The heap half. Reference counted, shared on assignment, destroyed when the last owner goes |
| Generics | Monomorphized. `largest<T: numeric>` becomes a real function per type, no dispatch |
| Interfaces | A constraint a generic can name, and a value only a class can be stored as |
| Enums | A tag plus an optional payload. `match` has to cover the cases |
| Ownership | One owner. Giving a value away is `mv`, and the call site has to say it too |
| Nullability | Non-null unless you write `T?`. `null` does not fit in a plain `int32` |
| Operators | Declarations you write yourself. Suffix ones too, so `1m + 50cm` can mean something |
| Closures | `function<int32(int32)>` is a value. A closure captures what it reads, by value |
| Arrays and maps | `array<T>` holds one type, `map<K, V>` wants a hash and an `==`. Neither is a PHP array |
| Pointers | `ptr<T>` when you want the address. The dangerous arithmetic sits in `unsafe` |

## It will not run your PHP

The types, ownership and memory model are a different language, so a PHP file isn't a head start, it's a list of things to rewrite.

It runs in production today, and it's still young. What's missing is [listed](https://echoc.dev/reference/limitations).

## Install

A release is three binaries: `echoc` (standard library built in), `epm`, and `echo-checker`, which `echoc prove` asks.

macOS and Linux:

```bash
curl -fsSL https://raw.githubusercontent.com/echolang/echo/master/install.sh | bash
```

That installs to `/usr/local/bin`, with `sudo` only if that directory isn't yours. Elsewhere:

```bash
curl -fsSL https://raw.githubusercontent.com/echolang/echo/master/install.sh | ECHO_INSTALL_DIR="$HOME/.local/bin" bash
```

Windows (PowerShell):

```powershell
irm https://raw.githubusercontent.com/echolang/echo/master/install.ps1 | iex
```

That puts `echoc` and `epm` under `%LOCALAPPDATA%\echo\bin` and on your user `PATH`. Open a new terminal, the current one won't see it. There's also `echo-windows-x86_64-setup.exe` (and a zip) on the [latest release](https://github.com/echolang/echo/releases/latest). A Windows release ships its own clang, lld-link and sysroot.

```bash
echoc --version
epm --version
```

### Prebuilt platforms

| Platform | Asset |
|---|---|
| macOS on Apple Silicon | `echo-macos-arm64` |
| Linux on x86_64 | `echo-linux-x86_64` |
| Linux on ARM64 | `echo-linux-arm64` |
| Windows on x86_64 | `echo-windows-x86_64` |

Intel Macs and Windows on ARM have no release: [build from source](https://echoc.dev/guide/installation#building-from-source). `epm` needs `git` on your `PATH`.

## Two commands

```bash
echoc run hello.eco
echoc build -o hello hello.eco
./hello
```

| | `echoc run` | `echoc build` |
|---|---|---|
| Default | `--debug` | `--release` |
| `assert` and runtime checks | kept | dropped |
| Output | runs in this process | a native binary |
| Needs `clang` | no | yes |

An `assert` that fires under `run` can pass silently under `build`. Either command takes the other mode:

```bash
echoc run --release hello.eco
echoc build --debug -o hello hello.eco
```

`build` needs `clang`: `xcode-select --install` on macOS, your distro's package on Linux, already included on Windows. The binary it writes runs on any machine of the same platform, no Echo installed.

Two more you'll want soon:

```bash
echoc test     # the test blocks next to your code, one process each
echoc prove    # the laws
```

`run` and `build` don't compile `test` blocks or laws at all, so the shipped binary carries none of it.

## What else is in the box

- `echoc lsp` for any editor, plus the [VS Code extension](https://github.com/echolang/echolang-vscode)
- `echoc build -g` and lldb steps through your `.eco` source
- `echoc run --profile` says which functions took the time
- `--target-os wasi` builds WebAssembly, and `extern { }` calls straight into C
- `epm` pulls dependencies from git

## Read more

The manual is at [echoc.dev](https://echoc.dev). Start with [what Echo is](https://echoc.dev/guide/what-is-echo), [your first program](https://echoc.dev/guide/first-program), [a tour](https://echoc.dev/guide/tour), or [coming from PHP](https://echoc.dev/guide/coming-from-php).

## Try it

Install it, then write one law about a function you're sure is correct. Worst case, you were right.

## License

Apache License 2.0. See [LICENSE](LICENSE).
