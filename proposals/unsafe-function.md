# `unsafe function`, and the end of `#[echoc::raw]`

Status: built, 2026-12-25. The reasons live in [aliasing.md](../notes/aliasing.md) now, this is the design as it was decided.

## The rule

**A function is safe or `unsafe`, and its signature says which.** Calling an `unsafe` one is a promise the
compiler cannot check, so the call sits in an `unsafe { }` block. There is no third kind.

`#[echoc::raw]` is a third kind today. It means "calling this is `unsafe` for some `T`", it is written only in the
standard library, nothing in the signature shows it, and it covers three different contracts:

| Contract | Functions | Becomes |
|---|---|---|
| makes a `T` out of bytes | `mem::bit_cast`, `mem::zero`, `array::commit`, `slot()`, `&$a[]` | a constraint, `T : plain` |
| the caller keeps the index in bounds and the slot filled | `mem::buffer`'s `at`, `sub`, `take` | `unsafe function` |
| only valid after a true `advance()` | the cursors' `current()` and `key()` | an ordinary function |

It is wrong in both directions as it stands:

```echo
$it = $names->iterate();        // array<string>
while ($it->advance()) {
    echo $it->current();        // refused today, and correct
}

mem::buffer<int32> $b;
$b->resize(2);
echo $b->at(100000000);         // accepted today, reads out of bounds
```

## `unsafe function`

```echo
public struct buffer<T>
{
    /**
     * `$index` is below `capacity()`, and the slot holds a value.
     */
    unsafe function at(usize $index) : T&
    {
        unsafe {
            return &$this->data:$[$index];
        }
    }
}

unsafe {
    echo $b->at(0);
}
```

- **Where it is written.** Among `const` and `static`, before `function`, in any order. A free function, a method,
  a static method, or a function in an `extern { }` block. Anybody can write one, not just the standard library.
- **The body is not an unsafe region.** The word on the signature is the caller's promise. What the body promises
  is marked where it happens, as an `unsafe` block is not inherited by a function declared inside it today.
- **It is not part of the signature's identity.** Two functions that differ only in `unsafe` are a duplicate, as
  with `mv`. Overload resolution never reads it, and the check comes after a call is settled.
- **`&name` needs `unsafe` too.** `function<R(P...)>` has no room for the word, so the promise is made where the
  reference is taken and covers every call through it.
- **It cannot answer an interface requirement**, since a caller through the interface would never see the word.
  Unsafe requirements can come later if something needs them.
- **Refused on** constructors, destructors, `init`, operators, `#[implicit]` conversions, closures, tests and laws.
  Most of those are called by the compiler, where nobody can write the block. A constructor that needs it is an
  `unsafe static function`.

### When a function should be one

When a safe-looking call can break memory or make a value its type does not allow, and the compiler cannot see it.

A `ptr<T>` in the signature is already that warning, so `mem::copy`, `mem::free` and pointer arithmetic stay as
[unsafe.md](../docs/memory/unsafe.md) has them. `mem::buffer` hides its pointer, which is why its unchecked
methods need the word: `at`, `sub` and `take`, and also `put`, `copy` and `move`, which carry no marker today.

## `plain`

A new built-in constraint, beside `numeric` and `integer`: **every bit pattern of `T` is a value of `T`.**

```echo
public function bit_cast<To : plain, From>(From $value) : To

function commit(usize $n) : void where T : plain
```

- **Plain:** integers, floats, an open enum with no payload, and inline arrays, vectors and structs of those.
- **Not plain:** a closed enum, a `bool`, any address or handle, a `T?`, a container, anything that owns.
- **A private or `const` field changes nothing**, which is what [casts.md](../notes/casts.md) already says of
  private ones. No address can hide in a plain struct, so the worst case is a wrong number.

The constraint shows in the signature and in completion. It also turns the `die()` in `commit()`, `slot()` and `&$a[]` for
owning elements into a compile error, so those `const if` branches go.

`bool` is not on the list. It is loaded as one bit, and LLVM leaves that undefined for a byte that was not stored
as one.

For a type that is not plain, two `unsafe` functions remain:

- `mem::assume_bits<To, From>($v)`, the unconstrained `bit_cast`
- `array::assume_filled($n)`, the unconstrained `commit`, for an array of pointers that C filled. It still refuses a
  `T` that owns something

`slot()` and `&$a[]` need no twin: `$a[] = $v` does that job. Nor does `mem::zero`: `mem::fill_bytes` through a
cast is already `unsafe` for such types.

## Cursors

`current()` and `key()` lost the marker, and check themselves in every build with `mem::cold_die`. `foreach` pays
nothing: the optimizer drops the check there, and all 40 benchmarks compile to the same instructions as before.

A map cursor goes back to "before the first" when `advance()` answers false, with nothing left to visit, since its
position may otherwise be an empty slot. `ordered_map`'s cursors never had the marker and read out of bounds in a release build;
they check now too.

## Laws

A law reads every `T` as a real value. Outside `unsafe` the language now guarantees that, with one exception
that `prove` handles:

- **A struct with an invariant can be plain**, and `bit_cast` can then make one that breaks it. Only `prove` knows
  invariants. It reports this as an invariant that is not kept, as it does for a field write. `build` accepts the
  program.

## Does it break our code?

**One line, in echOS.** Nothing in `echolibs`.

The finished compiler type-checked 104 modules (libraries, apps, echOS, epm), and was compared with
the current branch:

| Site | Why | Fix |
|---|---|---|
| `echOS/system/vk/src/gpu.eco:202` | `commit` on an `array<ptr<VkPhysicalDevice_T>>` filled by C | `assume_filled` in `unsafe` |

- **`bit_cast`:** all 126 lines that use it in our projects go from one number type to another.
- **`mem::buffer`:** not used outside the standard library, apart from one editor fixture.
- **`bool`:** visu used `zeroed<bool>` and has already moved off it.
- **If private fields made a struct not plain**, libtcp's `tcp::Event` would break, and 19 of the 104
  modules with it, mostly through vendored copies. That is why they do not.

**What this did not cover:**

- Eight modules stopped before type checking, six of them over a package missing from `vendor/`: marionotes, four
  echOS apps, the echOS hello example, the SDK app template and metal-php.
- Nothing was run. This shows what compiles, not how it behaves.

### What the branch already breaks

Separate from this proposal, and larger. The current branch refuses code in many of these projects through its
other new checks:

- `ContainerBuiltFromFields` in **libmysql** (`view.eco`, three `string::view(null, 0)`)
- `UnsafePointerCast` in apps that vendor an old libcurl. 1.0.3 passes, so they need an update
- `UnsafePointerCast`, `UnsafeExternWrite` and `NoValueToStartWith` in echOS

`#[echoc::raw]` itself refuses nothing in any of them.

## Where it goes in the compiler

- **Parser:** `take_funcdecl_keyword` takes the word. `unsafe {` and `unsafe law` already start with it, so every
  scan that decides what a statement is needs the third case.
- **`FunctionDeclNode::is_unsafe`**, read through the template. No effect on mangling or codegen.
- **`TypeChecker`:** one check on a settled call and one on `&name`, both using `in_unsafe()`. The standard library
  is not exempt.
- **`plain`** is a constraint atom in `TypeParser`, answered by one predicate that replaces
  `AST::raw_value_refusal`.
- **Removed:** `#[echoc::raw]`, `hands_out_raw`, `check_raw_value` and its reading of an owner's type arguments.
  `ASTUnassignedLocals` skipped the bodies of marked functions. Now a local whose address goes out as a raw pointer in
  `unsafe` counts as assigned.
- **Tooling:** `-p decls`, the language server and `echoc abi diff` show the word. Adding it to a public function
  breaks callers' source, not their binaries.
