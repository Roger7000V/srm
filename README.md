# srm

Overwrite files before deleting them on Linux, macOS, and Windows.
This project is a C11 rewrite of the [original srm](https://srm.sourceforge.net).

**Deletion is irreversible.** Try it on disposable files first. SSDs, snapshots, and backups
can retain copies even after an overwrite.

## Highlights

- **Work in parallel** with `-j 4` to process up to four files at once.
- **Track progress** with `-p` to see completed paths, bytes written, and time left.
- **Skip locked files** by default or use [`-k`](#locked-files) to ask apps to quit.

### Fixes

- srm checks for locks before writing and processes overlapping paths only once.
- Skipping a file keeps its parent directories.
- Progress counts each scan failure, and log errors no longer interrupt the batch.

```console
$ srm -r -j 4 -p tmp/
progress: 19.0% | 520/2740 | 5.65 MiB | 00:44 remaining
```

## Usage

| Command | Result |
| --- | --- |
| `srm -i notes.txt` | Ask before deleting a file |
| `srm -rf tmp/` | Remove a directory tree without prompting |
| `srm -rx tmp/` | Stay on the starting volume |
| `srm -v -- -draft` | Remove a file named `-draft` and print its name |
| `srm --help` | Show all options and examples |

## Behavior

- By default, srm writes zeros once. Other modes are OpenBSD (`-P`), DoD (`-D`), DoE (`-E`),
  RCMP (`-C`), and Gutmann with a final zero pass (`-G`).
- Removing a symlink or junction leaves its target intact. For hard links, srm overwrites
  the data only when removing the last name.
- Progress appears automatically in a terminal. Use `-p` for a final summary in logs.
  `-v` lists removed paths on stdout. `-vv` does both.
- Exit codes are `0` for success, `1` for processing or output errors, and `2` for invalid input.

## Locked Files

A conflicting lock counts as a failure. Other files continue. `-f` never closes an app.

**Save your work before using `-k`.** It asks the app holding a lock to quit and may force
it to close after two seconds if it still blocks the file. Unsaved work can be lost.
Only verified apps owned by the current user are eligible. For a numeric name, use `srm -k -- 123`.

## Build and Test

Use [Xmake](https://xmake.io) 2.8.7+ and a C11+ compiler.

```sh
xmake
xmake test
xmake run srm -h
```

Download the ZIP for your target from [Build and Test][build]. Each contains only `srm`
or `srm.exe`. For example, use `srm-win-x86_64.zip` for 64-bit Windows on Intel or AMD.
On Linux and macOS, run `chmod +x srm` after extraction.

| Platform | Architectures |
| --- | --- |
| Linux (glibc) | x86, x86_64, ARMv7, ARM64 |
| Alpine Linux (musl) | x86 |
| Windows (MinGW-w64) | x86, x86_64, ARM64 |
| macOS | x86_64, ARM64 |

## Limits

Use trusted local directories that other programs are not changing. A write or flush failure
stops work on that file. Bytes already overwritten cannot be restored. Only the main data
stream is covered. See [GNU's notes on overwriting files][limits].

## License

The rewrite uses the [MIT License](LICENSE). The [original MIT/X11 terms](NOTICE)
apply to code retained from srm 1.2.15.

[build]: https://github.com/Roger7000V/srm/actions/workflows/build.yml
[limits]: https://www.gnu.org/software/coreutils/manual/html_node/shred-invocation.html
