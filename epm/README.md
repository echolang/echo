# epm

A package manager for Echo. It resolves, fetches and vendors. It never compiles
anything. It writes a `module.eco` only as a whole new file (`epm init`) or as
the one `#[requires:]` line `epm add` was asked for.

A released `epm` arrives next to `echoc` from the installer. This tree
is the bootstrap: path-depends on `../../echolibs/libjson`,
`../../echolibs/libcurl` and `../../echolibs/libcommand`, compiled by this
tree's `echoc`.

```bash
# from this directory, with this tree's echoc (it must understand -p manifest)
../build/echoc test
../build/echoc build

# epm shells out to echoc. A released epm looks next to itself first
# (install.sh puts both in the same directory). ECHOC wins when set,
# which is how this tree points at ../build/echoc:
export ECHOC=$PWD/../build/echoc
```

```
epm --help
epm --version
epm init greet
epm init greet --yes
epm install
epm add echopack/calendar
epm add echopack/calendar@^0.1
epm search calendar
epm add --path ../../echolibs/libjson
epm add --path ../../echolibs/libcurl
epm add other --git https://example.com/other.git --range ^0.2
epm remove other
epm update
epm update other
epm verify
epm tree
epm run
epm run restgen api/petstore.yaml src/api
```

`epm --help` and `epm <command> --help` are the page; `epm add --help git`
is one option in full. Refusals go to stderr with the same `error:` shape
echoc uses. `-m, --module` names the project; omitted, epm walks up from
the working directory. `init` does not take `-m`: it creates a project,
it does not operate on one. `--version` is epm's own version. The package range
is `--range`.

`init` walks a short wizard and writes a new module into a new directory
named after it. Enter takes a default. `epm init greet --yes` skips the
questions and writes those defaults. A `module.eco` already there is a
refusal.

`install` applies `epm.lock.json` to `vendor/`. `update` is what re-resolves
within the declared ranges and rewrites the lock. A first `install` with no
lock file does an `update`.

A library that is already on disk is a path, not a package. `--path` writes
`#[depends:]` and stops there — same spelling epm uses to bootstrap itself
on `../../echolibs/libjson`, `../../echolibs/libcurl` and
`../../echolibs/libcommand`. `--git` is for
something epm has to fetch into `vendor/`.

After `epm install`, `vendor/` is on disk and `echoc build` needs no flags.
`epm.lock.json` is committed; `vendor/` is not.

A repo can hold more than one package. `#[requires: "org/lib/drivers/db" {...}]`
beside `#[requires: "org/lib" {...}]`, from the same source, is the directory
`drivers/db` of lib's checkout: one clone, one rev, one lock entry with
`"packages": ["drivers/db"]`. A vendored `#[depends:]` that leaves its checkout
is refused. Two names that nest (`lib` and `lib/drivers/db`) from different
sources are refused: they cannot occupy one `vendor/` directory.

A remote is a `Source`. The origin on a `#[requires:]` is a tagged locator
(`source: git "..."`, `source: repository "acme"`) or nothing at all; a later
host is another tag, not a new field. GitHub remotes list tags and fetch a
`module.eco` over HTTP; every other host (and GitHub when HTTP fails) uses git.
A git clone writes every file exactly as committed (no line-ending, filter or
`.gitattributes` conversion), so a tree hashes the same on every host.

## Repositories

A `#[requires:]` with no source is looked up in the root module's
repositories: HTTP indexes that list each package's versions, what each
version requires, and the archive it installs from. The protocol is pack's
`docs/protocol.md` (pack lives at https://pack.echoc.dev); a folder of static
JSON files is a complete repository.

```echo
#[epm::repository: { name: "acme", url: "https://packages.acme.dev" }]
#[epm::repository: { name: "pack", disabled: true }]   // only to opt out of pack

#[requires: "echopack/calendar" { version: "^0.1.2" }]
#[requires: "acme/billing" { version: "^2.0", source: repository "acme" }]
```

- The root's entries are asked in the order written, then `pack` last, unless
  a `pack` entry says `disabled: true`. A `pack` entry with a `url` moves pack;
  `EPM_PACK_URL` does the same from the environment (the manifest wins).
  A dependency's `#[epm::repository:]` is ignored.
- A name is answered by the first repository that knows it (HTTP 200); a 404
  asks the next one, and any other failure stops the resolve. Later
  repositories are never asked for a name an earlier one has.
  `source: repository "x"` asks only x.
- `epm.json` is fetched once per repository and a package's metadata once per
  run. Versions arrive with their requires, so no `module.eco` is read while
  resolving. A requirement with no source inside a package's metadata is looked
  up through the root's repositories; a git one is fetched from git.
- A yanked version is never picked by a new resolve. A version the lock
  already holds is still installed, yanked or not.
- Two packages of one repository whose metadata names the same upstream git
  url, one inside the other by name, at the same rev, share one archive and one
  lock entry, as a package inside another does with git.
- A package whose archive `path` is `<p>` and whose name ends in `/<p>` is a
  directory of the package named without that suffix, when the same repository
  lists that one from the same upstream at the same rev. Required alone, it
  brings the outer package along at its range: the whole archive is vendored at
  `vendor/<outer>`, and the lock has one entry for the outer package with the
  directory under `packages`. That is what lets `echopack/nexus/modules/http`,
  which `#[depends: "../.."]` on nexus, be required by itself.
- An archive is downloaded (redirects followed) into
  `~/.cache/echo/epm/dist/<sha256>.tar.gz` (`$XDG_CACHE_HOME`, or
  `%LOCALAPPDATA%` on Windows), unpacked with
  `tar -xzf <archive> --strip-components=1 --no-same-owner`, and `dist.path`
  is taken out of it. Its tree hash must equal the metadata's `dist.tree`. A
  different archive sha256 with the same tree is a warning (a host that
  recompressed it); a different tree is a failure, and nothing is moved into
  `vendor/`.
- `epm add <name>[@range]` without `--git` or `--path` looks the name up in
  the repositories. Without a range (after an `@` or with `--range`) it writes
  `^` the newest version that is not yanked (a release over a pre-release) on a
  line with no source, then resolves and vendors. An abandoned package is a
  warning.
- `epm search <query>` asks every repository whose `epm.json` has a `search`
  template and prints one package a line.

## Local checkouts

```echo
#[requires: "echolang/libjson" { version: "^0.1" }]
#[epm::local: { name: "echolang/libjson", path: "../../echolibs/libjson" }]
```

While the path exists, `vendor/echolang/libjson` is a symbolic link to it. While it does not, the entry does
nothing. Only the root's entries count.

- epm makes and removes the link. It never writes, hashes or deletes anything behind it, and never goes
  through a linked directory to remove something below it.
- `epm.lock.json` is the same with and without the checkout. The hash of a new git release is taken from a
  checkout in `vendor/.epm-published/`, which is removed again.
- What only a checkout requires is solved with every locked package held at its version, installed into
  `vendor/`, and recorded in `vendor/.epm-local.json` with every link epm made. Both are removed when nothing
  needs them, and the extras are solved again when the lock changes.
- An entry for a package nothing requires is a warning: another machine may have the checkout that does.
- `epm install --no-local` and `epm update --no-local` install the locked releases. `epm verify` fails on a
  link, and `epm tree` marks one `(local)`.
- A link in `vendor/` that no entry names is replaced by the locked release, and epm says so.

## epm.lock.json

`lockVersion` 3. Versions 1 and 2 still load, and the next `epm install`
rewrites them as 3. A git entry is unchanged from version 2. A repository
entry carries where it came from and the archive it installs from:

```json
{
  "name": "echopack/calendar",
  "version": "0.1.2",
  "source": { "kind": "repository", "name": "pack", "url": "https://pack.echoc.dev" },
  "rev": "4913ec50459a8ddbd2b713e3337cf492cc78b6fb",
  "sha256": "<tree hash>",
  "dist": { "url": "https://pack.echoc.dev/dl/echopack/calendar/0.1.2", "sha256": "<archive sha256>", "path": "" },
  "requires": []
}
```

`sha256` is the tree hash for every kind, the one `epm verify` checks. `epm
install` from a lock downloads `dist.url` and checks it against that hash; it
asks the repository nothing else.
