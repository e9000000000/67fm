# Testing

All automated checks are headless. `--selftest` creates no visible window or message
box. Control tests use a hidden parent window.

```powershell
.\build.bat
powershell -NoProfile -ExecutionPolicy Bypass -File tests\run-selftest.ps1
```

The runner writes `build\selftest.log` and fails if the exit code is non-zero or
the summary is not `failed=0`.

## Covered

- UTF-8 ↔ UTF-16 round trip (including astral characters).
- Byte/size formatting, filename sanitizing, URL filename derivation.
- HTML `SourceURL`, `<img src>` extraction, relative URL resolution, text URL
  extraction.
- Directory listing, hidden-file filtering, recursive search and result limits,
  folder-first comparison, unique destination names.
- Filesystem and archive-URL location parsing, `Up`, `Join`, `DisplayName`,
  `ParentPath`.
- This PC shell aliases, parent navigation, session restore and the Windows
  volume's capacity. A hidden file list checks the fixed two-column layout,
  drive-letter selection, usage and low-space bars, and folder zoom restoration.
- Session and settings (including view mode, font face/size, and search-scope) JSON
  round trips.
- Single-instance path payloads, including the empty payload.
- ZIP creation through miniz, central-directory listing at root and nested
  folders, single extraction, extract-all, search, content verification, entry
  count.
- Invalid path handling.
- Shortcut target and working directory round trip, Unicode/spaces, and no overwrite
  on name collisions. The test never executes the shortcut.
- Type-ahead: repeated letters cycle case-insensitively and wrap to the top;
  different letters refine the prefix, and no match preserves selection.
- A hidden file list checks that Shift+right-click requests program actions for
  the clicked item, a multi-selection or the background. Plain right-click
  requests the regular menu. No menu is displayed or command invoked.
- A simulated shell extension checks filtering by canonical verb, duplicate
  removal, labels, icons, disabled commands and dispatch of submenu offsets.

Expected summary: `summary passed=75 failed=0`.

## Manual (only when needed)

Do not use GUI automation in automated runs. For a release smoke test:

- Shift+right-click a ZIP file in its containing folder. Check that the dark
  67fm popup shows app actions without Copy, Delete, Properties or duplicate
  entries. With 7-Zip shell integration enabled, check its icon and extraction
  submenu. Try multiple files, a folder, a drive and empty folder space.
  Escape should go back one level or dismiss the root menu. Plain right-click
  keeps the regular menu. Inside ZIPs and the Recycle Bin, Shift+right-click
  should report that program actions are unavailable.
- Open a folder, navigate with double-click and Backspace/Alt+Up.
- Check brighter alternating rows and hover contrast; right-click an EXE and use
  Create shortcut. Confirm the new `.lnk` appears beside it and is selected.
- Open the bottom filter with Ctrl+F; close it with Esc.
- Toggle the filter between This folder and Subfolders.
- Cycle Details → One column → Two columns → icon views with Ctrl+wheel.
- Open View → List Font / Interface Font and change face/size.
- Confirm icon views load image and video previews asynchronously; other files use native icons.
- Check landscape/portrait images are aspect-fitted (not stretched) and that a
  PNG with transparency blends into the row background without halos or blocks.
- Drag details column separators and confirm widths persist after restart.
- Press Ctrl+G and confirm the Go menu opens, including Videos.
- From an icon view, choose Ctrl+G > This PC. Confirm two columns, volume labels
  and free/total space. Try Ctrl+wheel and Ctrl+0, then open a drive and check
  the original icon view. Alt+Up should select the drive in This PC. Check F5,
  tab switching, USB insertion/removal and reopening the session.
- Use Open in Terminal (Ctrl+Alt+T) on a folder.
- Set as Default File Manager, run `start .` in cmd, then restore Explorer.
- Create a folder and a file with New Folder / New File, then rename inline.
  Confirm the item stays selected and visible.
- Search all subfolders, select a match, then press Esc; confirm the file's
  folder opens with the file selected. Repeat using right-click → Go to File.
- Go up a level and confirm the folder you left is selected and scrolled into view.
- Click the path to edit it, then click the file list; confirm the address edit
  closes and the text is no longer selected.
- Copy an item into its own folder, choose Create copy, and confirm `name_2`, then `name_3`.
- Create/rename/delete an item; confirm Recycle Bin behavior.
- Open a ZIP, descend into a folder, extract one file and all files.
- Drag files from Explorer in, drag selected files out to Explorer, a browser file
  input, and a Telegram chat.
- Drag an image from a browser and confirm it lands in the current folder with a
  unique, safe name.
- Restart and confirm tabs/scroll/sort/window placement restore.
- Launch a second copy with a path and confirm it opens as a tab.
- Check 125/150/200% DPI.

Folder sizes: View > Calculate Folder Sizes is off by default and saved in settings.
Two workers with below-normal CPU priority scan the active filesystem tab using directory
metadata only, with normal I/O priority. Subdirectories are shared between workers,
including when scanning one large folder. Hidden/system files count; reparse points
are not followed. Pending sizes show animated dots, updated four times per second
only while the scan is active. Sizes
are logical bytes (hard links count per name), not allocated disk space. A >= marker
means some entries could not be counted. Totals describe the current scan;
returning to a tab or pressing Refresh starts a fresh scan. No totals are saved to disk. ZIP folders and recursive search results are not scanned.
There is no polling of filesystem changes or scanning of inactive tabs. Navigating,
disabling the setting, and starting recursive search cancel obsolete work. An OS
request already in progress can still take time on a slow or disconnected drive.

Headless checks cover nested/hidden totals, empty folders, unavailable folders,
cancellation, replacement of a worker job, default-off and saved settings.
Manual smoke: enable the option, sort by Size, switch tabs during a scan, refresh,
and disable it. Confirm selection and inline rename remain usable during updates.

Folder-size throughput check (2026-11-24): local synthetic tree, 512 directories
and 8,192 one-byte files; six alternating runs, filesystem cache warm. A standalone
harness reproduced the previous serial background-I/O scan and compared the new
worker queue, verifying identical byte totals. Median for eight top-level folders:
30.2 ms before, 20.6 ms after (1.47x); one top-level folder: 29.8 ms before, 17.7 ms
after (1.69x). This is a metadata-cache benchmark, not a cold-disk or network-drive
guarantee. Disk contention and filesystem layout can change the gain.


Fast NTFS mode: View > Fast NTFS Folder Sizes (Administrator) enables folder sizes
and requests UAC approval for a read-only scanner. The normal file-manager window
stays unelevated. The helper is another process of the same EXE; there is no service,
installer, or extra binary. One approval lasts while the helper remains connected.
Canceling UAC or encountering unsupported storage reports an error; it does not
silently substitute old totals. Network shares and mounted-folder volumes are not
supported by this mode; use the ordinary folder-size option for those locations.

Each request reads the volume's current MFT, even for a small folder. This option is
intended for large trees; the ordinary directory scanner can be cheaper for small
folders. No file-table index or calculated totals persist between requests. Hard
links count once per non-DOS name, and junctions/symlinks are excluded with partial
totals marked >=. Unlike the ordinary scan, the elevated scan can count entries
whose ACLs prevent normal enumeration. Concurrent filesystem changes can make any
live scan inconsistent; these results are not an atomic filesystem snapshot.

Manual elevated validation (2026-11-24), performed separately from --selftest:
- On C:\Users\e, a fresh scan of the 3,491,233,792-byte MFT (3,409,408 records,
  19 extents) took 3.703 s using four queued 8 MiB reads on the local Phison NVMe.
  This excludes the UAC interaction. The initial serial-read prototype took 8.797 s.
  The one-second target has not been met. The earlier directory-walk benchmark
  was still incomplete after roughly a minute and was stopped.
- A controlled fixture with resident data, a 1 MiB file, and hard links in the
  same and different folders returned exact expected logical byte totals.
- Resizing the resident file immediately before a second scan changed both hard
  link totals correctly (123 -> 321 bytes), without an explicit volume flush.
- Canceling a live scan returned in 0.328 s; another request then succeeded through
  the same helper. Parent and helper processes exited after the test.
- Headless tests cover record fixups, malformed attributes, 64-bit nonresident
  sizes, DOS aliases, ancestry, hard links, extension records, reparse points,
  stale file references, cancellation, and rejection of invalid helper arguments.

The test harness and measured logs are under build/ntfs-client-test.* in this
workspace. It is a manual UAC test, not part of the automated self-test runner.


Recycle Bin: Ctrl+G > Recycle Bin opens the Windows Shell namespace inside a tab.
Select one or more entries and use right-click > Restore (also in the File menu).
Windows restores their original locations and handles conflict/confirmation UI.
F5 and returning to the tab refresh its contents; Ctrl+F filters the current bin,
even when the recursive-search toggle is on. The address is shell:RecycleBinFolder
and survives session restore. Rename, delete, paste, drag-out, and browser drops
are disabled in this location. Double-click does not open the private recycled file.

Headless checks cover virtual location parsing/navigation, session round trips,
and rejection of ordinary files by the restore function. A separate controlled
integration check on 2026-11-29 recycled and batch-restored two identically named
Unicode files from different parent directories and one nonempty directory. All
three restored to the correct paths with their contents intact, disappeared from
the bin, and the test fixture was cleaned up. Existing recycled items were untouched.


Folder scroll memory: leaving a folder records its first visible row by location.
Reopening it through Back/Forward, Up, the address bar, or a new tab restores that
row. Positions for closed tabs/folders persist in session.json across restarts,
including after closing all tabs. Existing open tabs keep their own positions.
Filtered/search-result lists do not replace the ordinary folder's saved position.
Explicit file reveals (Go to File, opening a file path) still scroll to the file.
If the folder shrinks, the position is clamped to its new scroll range.

Headless checks cover path-key normalization, persisted positions without open
tabs, migration of older sessions, and a hidden file-list control whose restored
scroll survives an unchanged filter. Manual smoke: scroll folder A, enter B,
return with Back/Up, reopen A in a new tab, then restart and reopen A.

## Thumbnail responsiveness

Headless regression checks simulate a 250 ms shell provider and verify that
navigation/reset and destruction return without waiting, stale folder results
are discarded, and failures are cached until navigation. Extension checks allow common image and video formats while keeping
`.mts`/`.ts` TypeScript and PDF files out of thumbnail handlers. A hidden 1,000-entry
mixed image/source list measures set/sort/first paint; this excludes disk listing
and image decoding. The benchmark is logged without a timing assertion, since
shared-machine load varies.

The thumbnail test writes an 8 × 4 translucent WebP with a `.png` filename in
the temporary test directory. It checks that the real preview worker produces
a 48 × 24 bitmap with premultiplied alpha.

Manual smoke: open the reported `match-3-4/tests/unit` directory in Details and
icon modes, then a directory of 1,000 images and videos. Scroll and switch folders while
previews load. Source files should not start video thumbnail providers; actual
images and videos may still use COM Surrogate, but decoding stays off the UI thread.

Measured on this machine (2026-12-01, release build): 1,000 mixed entries
set/sort/first paint took 7.19 ms; 65 checks passed. EXE size: 807,936 bytes.

## Paste conflicts

Paste over an existing file and check the three-button popup: Replace, Create
copy, Cancel. Replace continues through the shell's overwrite confirmation;
Create copy uses the next available `name_2`, `name_3`, etc. Cancel (or Escape or
closing the popup) stops the remaining paste items; already completed items stay.
Check copied and cut files, repeated conflicts, and directories. Pasting a copy
into its own folder disables Replace; moving to its own folder is a no-op.
No automated test should open these dialogs or overwrite user files.

## Recycle Bin deletion

Manual smoke with disposable files: recycle two files with the same name from
separate folders, open Recycle Bin, and delete one using Del. Cancel the shell
confirmation first and verify both remain; repeat and confirm that only the
selected item disappears. Select multiple items (including a folder) and use
right-click > Delete permanently; also check Edit > Delete permanently and
Restore. Refresh must reflect canceled or partially completed operations.
Deletion uses shell PIDLs and the shell confirmation, never recycled file paths.
Automated tests must not permanently delete existing Recycle Bin contents.
