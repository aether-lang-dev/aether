# std.fs and the trash (design, not built)

Status: a proposal for review. Nothing here is implemented.

Grove, a file explorer written in Aether, deletes to the trash and wants to
undo that: `fs.trash_restore(id) -> (string, string)`. `std.fs` has nothing
for the trash today, so restoring needs the other half too. This note says
what each platform offers, proposes an API, and lists the decisions to make
before building it.

## What each platform offers

| | Move to the trash | Where it goes | Restore |
| --- | --- | --- | --- |
| Linux, BSDs | No system call. The FreeDesktop Trash specification: a file and a `.trashinfo` record | `$XDG_DATA_HOME/Trash/files/<name>`, with `info/<name>.trashinfo` holding `Path=` (URL-encoded, absolute) and `DeletionDate=`. On another volume: `$top/.Trash/$uid/` (shared, sticky) or `$top/.Trash-$uid/` | Move `files/<name>` back to `Path=` and delete the record. Every desktop's trash reads the same records, so a file trashed by Grove shows in Files or Dolphin and the reverse |
| macOS | `-[NSFileManager trashItemAtURL:resultingItemURL:error:]` (10.8+), from C through the Objective-C runtime, as std already reaches AppKit elsewhere | `~/.Trash/<name>`, renamed on a clash. The call returns the new URL | No public API. Finder's Put Back reads private metadata. We can only move the item back from where the call put it, to a path we recorded |
| Windows | `IFileOperation` with `FOFX_RECYCLEONDELETE` (Vista+), or `SHFileOperationW` with `FOF_ALLOWUNDO` | `X:\$Recycle.Bin\<SID>\$R<random>.<ext>`, beside `$I<same>`, a small record holding the original path, size and time | No API for one file. Enumerate the Recycle Bin shell folder and invoke the item's `undelete` verb, or move `$R…` back to the path in `$I…` and delete `$I…`, which is what Explorer does |

## Proposed API

```aether,fragment
// Move `path` to the trash: (id, ""), or ("", why). The id restores it.
fs.trash(path: string) -> (string, string)

// Put a trashed item back where it was: (path restored to, ""), or ("", why).
// Refuses, leaving the item in the trash, when something is there now.
fs.trash_restore(id: string) -> (string, string)

// What this user's trash holds, for a "recently deleted" view.
fs.trash_list() -> (*TrashEntry[] or a list, string)   // id, original path, when
```

The `id` would be:

- on Linux and the BSDs, the trash directory plus the entry's name, since the
  name is only unique within one trash directory;
- on macOS, the path the item now has in `~/.Trash`, with the original path
  recorded in an extended attribute on the item (say `org.aether.trash.origin`),
  because nothing else keeps it;
- on Windows, the `$R…` path, whose `$I…` record already holds the original
  path.

The id is a string because it has to outlive the process: Grove keeps an undo
stack across runs.

## Decisions for Paul

1. **Scope.** Is `trash` plus `trash_restore` enough, with `trash_list` later?
   A file explorer's undo needs only the first two, and the list is where most
   of the per-platform code is.
2. **macOS restore.** A file trashed by Finder can't be restored by us, since
   we never recorded where it came from. Is "restore what `fs.trash` trashed" an
   acceptable contract there, with Finder-trashed items refused with a reason?
3. **A clash on restore.** When something now exists at the original path,
   should it refuse (proposed), restore under a new name ("name (restored)"),
   or take a destination argument?
4. **Another volume.** On Linux, a file on a USB stick goes to that volume's
   `.Trash-$uid`, not the home trash. Do that, as the specification asks, or
   refuse to trash across volumes? Moving gigabytes home is what the
   specification exists to avoid.
5. **Sandbox and capability.** `trash` writes outside the path (the trash
   directory, the record). Under `enforce`, does a grant on `path` cover it, or
   does the trash directory need a grant of its own? It also stays behind
   `--with=fs` under `--emit=lib`.
6. **Home of the code.** `std.fs` (the request), or a `std.fs.trash`
   submodule, since it needs COM on Windows and the Objective-C runtime on
   macOS, which `std.fs` has not linked so far.

## Testing

- **Linux and the BSDs:** point `XDG_DATA_HOME` at a temporary folder, trash a
  file, check `files/` and the `.trashinfo` record against the specification,
  restore it, and check it's back and the record is gone. A second run checks
  the clash rule. This needs no desktop.
- **Windows:** GitHub's runners have a Recycle Bin, so the round trip can run
  in CI. Wine's Recycle Bin is partial, so the test would skip under Wine.
- **macOS:** `~/.Trash` exists on the runners, and the round trip can run
  there, restoring through the recorded attribute.

## Not proposed

- Emptying the trash, and deleting single items from it: destructive, and
  every desktop already does it.
- Watching the trash for changes.
