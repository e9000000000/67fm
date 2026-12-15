# 67fm

A native Windows file manager built around one panel with tabs. Small, dark, and
fast: no browser engine, no installer, no telemetry, no background indexer.

## Features

- **Tabs, not panels.** Tabs can show folders, ZIP contents, This PC, or the Recycle Bin.
  Tabs share the full caption row. Drag tabs to reorder, middle-click to close,
  and restore the whole session on the next launch.
- **Breadcrumbs + address bar.** Click any path segment or press `Ctrl+L` to type
  a path. Use `Alt+Left`/`Alt+Right` for history and `Alt+Up` for the parent
  folder; there are no navigation buttons.
- **This PC.** Press `Ctrl+G` and choose **This PC** to see drives in two columns.
  Each local drive shows a usage bar and free space out of its total capacity.
  Double-click a drive or press `Enter` to open it in your usual view. At the
  drive root, `Alt+Up` or `Backspace` returns to the drive list.
- **Fast details list.** Name, size, modified date, and type; folders first;
  click headers to sort; drag column separators to resize; type-ahead selection;
  inline rename (`F2`). Column widths are remembered.
- Zoomable view modes: `Ctrl+wheel`, `Ctrl++`, `Ctrl+-`, or `Ctrl+0` moves
  through Details → One column → Two columns → Small icons → Medium icons →
  Large icons → Extra large icons. File previews/thumbnails appear in every view
  mode, scaled to preserve aspect ratio with transparent areas blended into the
  row background. **List Font** and **Interface Font** are separate dialogs in the View
  menu; the UI font covers tabs, menus, path bar, and search bar.
- **File operations.** Cut/copy/paste (a pasted item that collides gets a
  `name_2`, `name_3`, ... name), new folder, new file, delete to the Recycle Bin,
  properties, Open With, Show in Explorer, Open in Terminal, copy path.
- **Program actions.** Hold `Shift` and right-click files, folders, or a drive
  for a compact 67fm menu of installed app actions with icons. Click a group
  such as 7-Zip to see its commands. Press Left or Esc to go back.
  Shift+right-click empty space for folder actions. A regular right-click
  still opens the usual file menu.
- **Optional default file manager.** File → Set as Default File Manager makes
  `start .` and other folder opens use 67fm for this Windows user; Restore Windows
  Explorer Default undoes it. Special shell folders still belong to Explorer.
- **ZIP archives as folders.** Double-click a `.zip` to browse it, navigate
  nested folders, and extract a selection or the whole current folder (`Ctrl+E`).
- **Drag and drop.** Drop files from Explorer to copy them into the current
  folder, drag files out to Explorer, and drop an image or link from a browser to
  download it into the current folder.
- **Bottom filter.** Press `Ctrl+F` to open a filter bar at the bottom; `Esc`
  closes it and clears the filter. The right-side button switches between
  filtering this folder and searching all subfolders recursively. Right-click a
  match and choose **Go to File** to open its folder with the file selected;
  closing the search on a selected match does the same.

## Build

Requires Windows 10/11 x64 with Visual Studio Build Tools (MSVC) and the Windows
SDK.

```powershell
.\build.bat
build\67fm.exe
```

The result is one executable with the static CRT. No DLLs, installer, or runtime
dependencies.

## Test

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File tests\run-selftest.ps1
```

The self-test is headless (`build\67fm.exe --selftest`).

## Keys

| Key | Action |
| --- | --- |
| `Ctrl+T` / `Ctrl+W` | New tab / close tab |
| `Ctrl+Tab` / `Ctrl+Shift+Tab` | Next / previous tab |
| `Alt+Left` / `Alt+Right` | Back / forward |
| `Alt+Up`, `Backspace` | Parent folder |
| `Ctrl+L` | Edit address |
| `Ctrl+F` | Open bottom filter |
| `Ctrl+wheel`, `Ctrl++`, `Ctrl+-`, `Ctrl+0` | Change view mode / reset to Details |
| `Ctrl+Shift+F` | List font dialog |
| `Ctrl+Shift+U` | Interface font dialog |
| `Ctrl+G` | Open Go menu |
| `Ctrl+Alt+T` | Open current folder in terminal |
| `F5` | Refresh |
| `Ctrl+Shift+N` | New folder |
| `Ctrl+Alt+N` | New file |
| `Ctrl+E` | Extract from ZIP |
| `F2` | Rename |
| `Del` | Delete to Recycle Bin |
| `Alt+Enter` | Properties |
| `Ctrl+A`, `Ctrl+C/X/V` | Select all, cut/copy/paste |

## Notes

- Network access is only used for a download you start by dropping a URL or image
  from a browser.
- Files inside a ZIP are read-only; extract them to edit or open them normally.
