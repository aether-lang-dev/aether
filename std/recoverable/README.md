# std.recoverable

A small text file kept with the copy before it: written so that a crash
leaves the old file or the new one, and read back from the copy when the
file is damaged.

It is for what a program must not lose to a crash or a bad write: its
preferences, a save game, the list of what was open. `fs.write_atomic`
already keeps a write whole. This adds the rest: a file that is whole but
wrong (cut short by a full disk, or written by a version with a bug) still
has a good copy behind it, and the program is told which one it got.

```aether,run
import std.recoverable
import std.string
import std.fs

main() {
    // The caller's parser decides what is good. Here: a line "theme=...".
    check = |text: string| {
        if string.starts_with(text, "theme=") == 1 { return recoverable.GOOD }
        return recoverable.DAMAGED
    }
    dir, _made = fs.make_temp_dir("", "prefs")
    path = "${dir}/prefs.txt"

    _text, origin, _err = recoverable.read(path, check)
    println("first run: ${origin == recoverable.MISSING}")

    recoverable.write(path, "theme=light", check)
    recoverable.write(path, "theme=dark", check)
    text, origin2, _e2 = recoverable.read(path, check)
    println("${text}, the current file: ${origin2 == recoverable.CURRENT}")

    // Something writes rubbish over it.
    fs.write(path, "rubb")
    back, origin3, _e3 = recoverable.read(path, check)
    println("${back}, the copy before: ${origin3 == recoverable.PREVIOUS}")

    fs.remove_tree(dir)
}
```
```output
first run: true
theme=dark, the current file: true
theme=light, the copy before: true
```

## The two files

Beside `path` is `path.prev` (`recoverable.previous_path(path)`), the last
good copy before the one there now.

- `write(path, text, check)` copies the file it is about to replace to
  `path.prev`, then puts `text` at `path`. Each of the two goes to a
  temporary file that is renamed into place, so `path` is readable the
  whole time. It returns `""` or an error.
- `read(path, check)` gives `(text, origin, error)`. `origin` is `CURRENT`
  for `path`, `PREVIOUS` for the copy before it, and `MISSING` (with `""`
  for the error) when there is neither file: a first run.

## What a crash leaves

Each of the two files is written with `fs.write_atomic`: a temporary file,
synced, then renamed into place. That leaves the old file or the new one,
whole, never part of each. On Linux, macOS and the BSDs the directory is
not synced after the rename, so a write that has returned may still be
undone by a power cut, leaving the file before it; and `path` may come back
new with `path.prev` a version older than the one it replaced. On Windows
the rename itself waits until it is on the disk.

## The check

`check` is a closure of the text that returns `GOOD`, `DAMAGED` or `NEWER`.
It is the caller's own parser and validator: the module knows only that the
bytes are UTF-8 with no NUL, and at most `LIMIT` (1 MiB) of them. Text that
is to be written is put through the same check first, and refused when it
does not pass.

`NEWER` is for a file that is whole but was written by a later version of
the program. It is not read past, since the copy before it would be older
still, and not written over: both `read` and `write` give an error and
leave it as it is.

## What is an error, and what is not

Only the check chooses a copy. That is the rule the rest follows from:

| What is found | `read` gives | `write` does |
| --- | --- | --- |
| neither file | `MISSING`, no error | writes `path` |
| `path` good | `CURRENT` | `path` to `path.prev`, then the new `path` |
| `path` damaged or gone, `path.prev` good | `PREVIOUS` | writes `path`; `path.prev` stays |
| no good copy | an error | nothing |
| `path` from a newer version | an error | nothing |
| `path` damaged or gone, `path.prev` from a newer version | an error | nothing |
| a file that cannot be read, or is past `LIMIT` | an error | nothing |

A file that cannot be read (no permission, a failing disk, a directory in
its place) is an error and never a first run: a program that took it for
one would save its defaults over what the user had. On an error, use the
defaults for this run and do not save.

When neither copy is good, both are left as they are, so there is
something to mend by hand.

## Options: a larger limit, and setting damage aside

`read_with(path, check, o)` and `write_with(path, text, check, o)` take an
`Options`; `recoverable.options()` gives the defaults, which are what `read`
and `write` use.

```aether,fragment
o = recoverable.options()
o.limit = 8 * recoverable.LIMIT       // for path, path.prev and the text
o.set_aside_damaged = true            // write: move damage aside, save
err = recoverable.write_with(path, text, check, o)
```

`limit` replaces `LIMIT` for the file, the copy before and the text written.

With `set_aside_damaged`, a write that finds no good copy moves a damaged
`path` to `path.damaged` (or `path.damaged-2`, -3 and on, never over one set
aside before) and writes the new file, instead of refusing. A program that
cannot ask a person to mend its file by hand, a desktop app's settings say,
keeps saving, and the damaged text is still there. Only a copy the check calls
`DAMAGED`, or that is not UTF-8, is set aside: a file that cannot be read, is
past the limit, or is from a newer version is an error as before, with
nothing touched. A damaged `path.prev` stays until the next write replaces it.

## Limits

`path` is replaced by a rename, so where it is a symbolic link the link is
replaced by a file, and what it pointed at is left as it was.

One writer for a file. Two processes writing the same path can each
replace the other's copy before. The files are plain text that anyone who
can read the directory can read: keep secrets elsewhere.

A port of `read-snapshot` and `write-snapshot!` in
[moi](https://github.com/moi-meta/moi) (MIT), with moi-settings' handling of
a newer file.
