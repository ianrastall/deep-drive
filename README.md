# Deep Drive

A fast two-pane file manager for Windows with instant search across whole drives.

**[Download the latest release](https://github.com/ianrastall/deep-drive/releases/latest)** for 64-bit Windows 10 or 11. There are two ways to have it:

- **Installed:** run `DeepDriveSetup.exe`. It needs no administrator, adds *Deep Drive* to the Start menu, and is removed like any other program. Running a newer one updates it. If an unpacked copy opens your folders already, the first start offers to take over its settings and index.
- **Portable:** unpack the zip into a folder of your own that can stay where it is, such as `C:\Tools\Deep Drive`, and start `file-db.exe`. The file `portable.txt` in it makes it keep everything in that folder.

The program is not signed, so Windows SmartScreen may warn about it.

**Where your things are:** the settings (`file-db.ini`), the `index` folder and what else is mentioned below are in Deep Drive's *data folder*. For the installed version that is `%LOCALAPPDATA%\Deep Drive`, for the portable one its own folder. Removing the installed version hands folders and Win+E back to File Explorer and deletes the index; your settings stay.

It is part of Oberon, a set of Windows programs with a C17 core and a C++23 window; [notes for development](HANDOFF.md). It is built on `file-db` (`fdb`), an engine that also works on its own:

Ultra-lightweight C17 file indexer and 100% error-free PCRE2-JIT regular expression search engine, accelerated by a compact 256-entry block trigram index and inline x86-64 SIMD assembly.

Designed as a reusable static C library (`libfdb_core`, [`include/fdb.h`](include/fdb.h)) with a thin standalone CLI (`fdb.exe`), ready to snap directly underneath a lightweight TUI or GUI file browser.

## The Window: Deep Drive (`file-db.exe`)

A file manager with two folder panes, built on the search engine below.

- **Folders are live.** Both panes read the real disk in the background and update by themselves when another program changes something. `F5` reads them again.
- **Two views:** *Details* (the default) and *Extra Large* icons with picture previews. Each pane keeps its own view, folder, columns, search and sort order.
- **Tabs** in each pane, each with its own folder, search, sort order, view and history. They are kept when the program closes. Drag a tab to move it along, right-click it to send it to the other pane, and drop files on a tab to put them into its folder.
- **The full Windows right-click menu**, with everything other programs add to it, plus Deep Drive's own commands. The add-ons run in a helper process, which is kept ready so that the menu appears at once. If one crashes, or takes longer than two seconds, you get a plain menu instead and the window carries on. Hold `Shift` for the extended menu.
- **Can stand in for File Explorer** when other programs open a folder, and for `Win+E`. See [Instead of File Explorer](#instead-of-file-explorer).
- **36 columns.** Right-click a column header to choose them, drag headers to reorder. Columns read from inside files (title, dimensions, length, version and so on) come from a helper process, so a faulty file add-on cannot crash the window. Those cannot be sorted by yet.
- **File operations:** cut, copy, paste, *Copy To*, *Move To*, rename, new folder, Recycle Bin, permanent delete, properties. Windows' own copy engine does the work, with its usual progress and questions. *Copy To* and *Move To* offer the other pane's folder and recent folders first.
- **Drag and drop** between the panes, onto folders in a list or in the tree, and to and from other programs. It moves within a drive and copies between drives; hold `Ctrl` to copy or `Shift` to move, or drag with the right button to be asked. In *Details*, drop on a folder's name to put files into it, or anywhere else in the list for the folder on screen. Dropping here never makes a shortcut.
- **All drives in view.** At the top right, each drive shows how much is free and how large it is, with a bar that turns red when less than a tenth is left. The figures follow by themselves every few seconds. Point at a drive for more, click it to open it, middle-click for a new tab, or right-click for its Windows menu. In a narrow window the drives take a row of their own. *View > Drives and Recycle Bin* hides them.
- **Recycle Bin** beside them, with what it holds and an *Empty* button (also *File > Empty Recycle Bin*). It says how much would be deleted, and asks first. Right-click it to empty it for one drive only. A click opens it in File Explorer.
- **Undo** (`Ctrl+Z`) covers copy, move, drag and drop, rename, new folder and Recycle Bin deletes, until the program closes. Replaced files, permanent deletes and an emptied Recycle Bin cannot be undone.
- Closing the window while files are being copied hides it; the program ends when the copy has finished.
- **Find duplicates** (`Ctrl+D`) in the folder on screen, among search results, or on all indexed drives. See [Duplicates](#duplicates).
- **An assistant** that suggests better names for files, or sorts them into folders, with a language model that runs on your own computer. See [The assistant](#suggestions-from-a-language-model).
- **The index stays current.** While Deep Drive runs, it follows each indexed drive: new, changed, moved and deleted files show up in searches, in results already on screen and in folder sizes, usually within two seconds. At the next start it catches up on what happened in between. See [The index](#the-index).
- **Searches can be stopped** with `Esc` or by typing something else. The text stays, so you can change it.
- **A damaged index is reported, not used.** The window reads each new index through once in the background. Folders keep working without one; index again to get search back. Damage to one drive's index leaves the others in use.
- **Dark mode by default.** Settings are kept in `file-db.ini` in the data folder.
- **Search by size, type and date**, with or without a regular expression:
  - *Size*: pick one, or type `> 100 MB`, `<= 4k`, `10 MB - 2 GB`, `= 0`. A plain `100 MB` means at least that. 1 KB = 1024 bytes.
  - *Type*: pick a group such as *Videos*, or type extensions: `pdf, docx`.
  - *Modified*: pick a period, or type `2024`, `2024-05`, `> 2024-05-17`, `2023 - 2024-05`, `last 7 days`. Results can be sorted by date.
  - *Inside this folder* limits the search to the active pane's folder.

| Key | Action |
| --- | --- |
| `Tab` (in a list) or `F6` | Other pane |
| `Enter` / `Alt+Enter` | Open / properties |
| `Backspace` or `Alt+Up` | Up one folder |
| `Alt+Left` / `Alt+Right` | Back / forward |
| `Ctrl+X` / `Ctrl+C` / `Ctrl+V` / `Ctrl+Z` | Cut / copy / paste / undo |
| `F2` / `Del` / `Shift+Del` | Rename / Recycle Bin / delete permanently |
| `Ctrl+Shift+N` | New folder |
| `Ctrl+T` / `Ctrl+W` / `Ctrl+Shift+T` | New tab / close tab / reopen the last closed tab |
| `Ctrl+Tab` / `Ctrl+Shift+Tab` / `Ctrl+1` to `Ctrl+9` | Next tab / previous tab / that tab (9 = the last) |
| `Ctrl+Enter` or middle click | Open a folder in a new tab |
| `Ctrl+N` | New window |
| `Ctrl+Shift+1` / `Ctrl+Shift+6` | Extra Large / Details |
| `Ctrl+F` / `Ctrl+L` | Search box / folder path |
| `Ctrl+D` | Find duplicates in what the pane shows; in a tab of duplicates, look again |
| `F5` | Refresh |
| `Esc` | Stop a running search, sort, folder or comparison; otherwise clear the search |

### Duplicates

*Tools > Find Duplicates* looks for files with the same contents, whatever their names. It covers what the pane shows: the folder with everything inside it, the results of a search, or on *This PC* all indexed drives. Right-click a folder for *Find Duplicates Inside*.

- **The index does the first step.** It knows at once which files share their size with another one, and only those are read. You can leave out small files, and see beforehand how many would be compared. A folder that is not indexed is listed from disk instead.
- **Then the contents are compared:** first the start and end of each file, and then, where those match, all of it (BLAKE3). That takes from seconds to hours, mostly depending on the drive. The tab shows how far it is, and goes on while you use other tabs. `Esc` stops it and keeps the groups found so far.
- **The results** have a tab of their own, with the files of each group together. Sort them by any column. They stay until you close the tab, but are not kept when the program closes.
- **Choose what goes:** select files yourself, or use *Edit > Select All but Newest* or *Oldest*. `Del` moves them to the Recycle Bin, and `Ctrl+Z` brings them back.
- **One copy always stays.** Deep Drive refuses to recycle every file of a group from here. Right before a file goes, it checks that the file and a copy that stays are still as they were compared. Files of Windows and of installed programs are left alone, and nothing is deleted for good. A hard link takes no space of its own, and is marked as such.
- Links, and files that are only online, such as in OneDrive, are left out, so nothing gets downloaded.

### Suggestions from a language model

Press *Assistant* in the toolbar, and then one of its two buttons, *Suggest Better Names* or *Sort into Folders*. It works on the files you have selected, or on all files in the folder if none are. Look over the list, untick what you do not want, and press the button below it. That is all; *Undo* takes everything back.

- **You decide.** If the list is not what you wanted, say so below it, for example *by year* or *all lower case*, and press *Try Again*. `F2` changes a single suggestion; when sorting, it does that for all selected rows. Undoing also removes the folders that were made, if they are empty.
- **The model only fills in names.** It cannot do anything itself. Deep Drive checks every answer: it cannot lead out of the folder, change the kind of file, replace a file or delete one. A name that adds or leaves out a word or number is marked, and not ticked. The same goes for source code, since other files may refer to it by name. Files of Windows and of installed programs, and hidden ones, are left out.
- **Nothing leaves the computer.** The model gets the names, kinds and dates of the files you selected, but not what is in them. It is told not to go online, and answers only to Deep Drive.
- **It makes mistakes**, above all when a name says little about the file. It never looks inside.
- Up to 300 files at a time. On a graphics card with 6 GB, 20 files take about 10 seconds; without one, several times as long. It takes about 3 GB of memory, starts when you first ask, and ends when you close the assistant, or after five minutes without a question.

**To set it up**, put two things into one folder, for example `model` in the data folder. If it is another folder, the assistant asks for it:

1. [llama.cpp](https://github.com/ggml-org/llama.cpp/releases) for Windows: everything in the zip file whose name ends in `bin-win-vulkan-x64.zip`. Deep Drive starts its `llama-server.exe` as a separate program, so a fault in it or in a graphics driver cannot take the window along.
2. A model in the GGUF format. Deep Drive was tried out with Qwen3.5-4B (`Q4_K_M`, 3 GB) and does not use its thinking mode, which is too slow for this. The older Qwen3-4B made more mistakes.

If it does not start, `model.log` in the data folder has what llama.cpp said.

### Instead of File Explorer

*Tools > Use Deep Drive Instead of File Explorer* is off until you choose it. Then folders and drives that you open from the desktop or from other programs, and *Show in folder* in browsers, open in Deep Drive, as a tab in the window that is already there. The taskbar, the desktop, *Open* and *Save* dialogs, Control Panel, and folders inside zip files stay with Windows.

- **`Win+E`** has a command of its own: *Tools > Open Deep Drive with Win+E*. Since autumn 2026 Windows 11 starts File Explorer for it without looking at any setting, so a small background process (`file-db.exe --win-e`, under 2 MB) has to catch the key. It starts when you sign in, and ignores all other keys. While a program that runs as administrator is in front, Windows hides keys from it, and `Win+E` opens File Explorer.
- **To go back**, choose the command again. Everything is put back as it was.
- **If Deep Drive is gone or does not start**, open `Back to File Explorer.reg` in the data folder. It is written before anything is changed. Before you move or delete the folder of a portable copy, switch back first. Uninstalling does it for you.
- Only your own user settings change (`HKEY_CURRENT_USER\Software\Classes`, under `Directory`, `Drive` and the old `Win+E` entry, and a `Run` entry for the new way), and no Windows files. What was there before is noted under `HKEY_CURRENT_USER\Software\Deep Drive`.
- Programs that start `explorer.exe` by name still get File Explorer.

From a command line or a shortcut:

```powershell
.\file-db.exe D:\projects                    # open a folder, in the window that is already open if there is one
.\file-db.exe --select D:\projects\notes.txt # open its folder and select it; /select,<path> works too
.\file-db.exe --new-window D:\projects       # in a window of its own
```

### The index

Each drive has an index file of its own in the `index` folder in the data folder, and one search covers them all. Choose a drive, or *All drives of this computer*, and click *Index Selected Drive*. Windows asks for administrator permission once, for the fast scan of NTFS drives. After that no more indexing is needed.

- **NTFS drives:** Windows keeps a journal of changes, also while Deep Drive is closed. Reading it needs no administrator rights. If the journal has moved on too far, for example after months, the status bar says that changes were missed; index the drive again.
- **exFAT and FAT drives** have no journal. Deep Drive compares the whole drive with its index after each start, at the lowest priority, and follows changes from then on.
- **Network folders** can be indexed but are not followed. Index them again to renew them.
- **One folder:** *Index Folder* makes an index of just that folder, for a drive that is not indexed as a whole.
- Folders that only an administrator can open are included by the fast scan, but changes in them are not noticed until the drive is indexed again.
- What changed is kept in memory and saved to `<drive>.changes`. When it becomes a lot, it is merged into a new index file in the background.
- The status bar says how current each drive is. An index from before version 0.6 (`file-db.fdb`) is used as it is until its drive is indexed again.

Not there yet: phones and cameras.

Sizes are the files' logical sizes. A file with several hard links is counted once per link, so `C:\Windows` looks larger than it is.

The engine is C17 (`src/*.c`); the window is C++23 without exceptions, RTTI or a framework (`src/app/`). Duplicates are found by the engine of [Dupes](https://github.com/ianrastall/dupes) (`dupes/`): a C17 scanner, and C++23 for the rules on what may go. Only `src/app/duplicates.cpp` talks to it.

## Architecture Highlights

- **Zero-Deserialization `mmap` Index (about 50–65 bytes/file all-in):**
  - **8-byte sizes** per entry, with folder totals computed at index time.
  - **8 bytes of dates** per entry (modified and created), and the file ID of every folder, by which changes are found again.
  - **8-byte tree entries** (`parent_idx` + 30-bit `name_offset` + `DIR` / `HIDDEN` bitflags).
  - **Deterministic monotonic BFS layout:** `entries[].parent_idx` is monotonically non-decreasing across the entire table, giving **$O(\log N)$ zero-disk directory browsing** (`fdb_get_children_range` / `fdb ls`) with 0 extra pointers stored.
  - **65,536-bucket delta-varint block trigram index:** Groups entries into 256-entry blocks so parent path prefixes are amortized across siblings and bitsets fit entirely in L1 cache (~496 bytes per 1,000,000 files).
- **Damage is found, not followed:** every offset and parent link read from the file is checked, unreadable pages end in an error instead of a crash, and new indexes carry a CRC-32C checksum. Indexes made before version 0.5 still work, but have no checksum, so a change that still looks like a valid index, such as one wrong letter in a name, can only be found after indexing again.
- **100% Error-Free Regex Matching (Zero False Negatives / Positives):**
  - Implements Russ Cox's sound regex-to-trigram boolean query calculus (`AND` / `OR` / `ALL`) across literals, alternations, counted quantifiers, lazy/possessive modifiers, and cross-boundary prefixes/suffixes.
  - Conservatively widens ambiguous or non-literal constructs (lookarounds, backreferences, inline flags, Unicode cross-script case folds) to `ALL`, then verifies surviving blocks with **native x86-64 PCRE2-JIT**.
- **Hand-Tuned x86-64 Inline Assembly ([`src/asm_x64.S`](src/asm_x64.S), [`src/asm_x64.h`](src/asm_x64.h)):**
  - `cpuid` + `xgetbv` runtime feature detection (with portable C17 fallbacks).
  - **SSE2 16-byte branchless byte folder** (`movdqu`, `pmovmskb`, signed `paddb`/`pcmpgtb` range mask, `pcmpeqb`/`pxor`) validating 7-bit ASCII, folding `A-Z` → `a-z`, and normalizing `\` → `/` across 16 bytes simultaneously.
  - **AVX2 256-bit bitset engine** (`vpand`, `vpor`, `vzeroupper`) plus **`bsfq`** and **`popcntq`** hardware bit scanning.
- **Hardware-Aware Crawler & Direct NTFS `$MFT` Mode ([`src/crawler.c`](src/crawler.c)):**
  - Automatically detects SSD vs. Mechanical HDD (`IOCTL_STORAGE_QUERY_PROPERTY` / `StorageDeviceSeekPenaltyProperty`, zero Admin privileges required).
  - **On Mechanical HDDs:** Uses 64 KiB `GetFileInformationByHandleEx(FileIdBothDirectoryInfo)` bulk reads ordered by a **C-SCAN 48-bit NTFS MFT FileId Elevator Min-Heap** on 1 thread so the disk head sweeps monotonically forward instead of thrashing across platters.
  - **Direct NTFS `$MFT` Fast Scan (*Index Selected Drive*, or the CLI in an Admin shell):** Uses `FSCTL_ENUM_USN_DATA` to stream `$MFT` sequentially at ~150+ MB/s—indexing an entire 2 TB mechanical HDD in **~5–10 seconds** instead of 30+ minutes of physical folder seeks. Sizes, dates and hard links come from each file's own `$MFT` record (`FSCTL_GET_NTFS_FILE_RECORD`), which adds to that time.
  - **On SSDs:** Uses a multi-threaded hybrid LIFO/FIFO deque with automatic `\\?\` long-path handling (>260 chars) and reparse-point cycle protection.

## Build & Test

```powershell
# MSYS2 UCRT64, with: pacman -S mingw-w64-ucrt-x86_64-{clang,cmake,ninja,pcre2}
$env:PATH = "C:\msys64\ucrt64\bin;$env:PATH"
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++
cmake --build build
.\build\test_fdb.exe

# The window's file, folder and undo code, tried out in an empty folder of your choice
mkdir $env:TEMP\fdb-test | Out-Null
.\build\test_app.exe $env:TEMP\fdb-test

# What a real language model suggests for some made-up names. Nothing is renamed
mkdir $env:TEMP\fdb-model | Out-Null
.\build\test_app.exe $env:TEMP\fdb-model model .\model

# Longer: random changes, followed and compared with the disk (seed 5, 60 rounds)
mkdir $env:TEMP\fdb-follow | Out-Null
.\build\test_app.exe $env:TEMP\fdb-follow follow 5 60

# The engine against 1500 damaged copies of an index of .\src, kept in another empty folder
mkdir $env:TEMP\fdb-damage | Out-Null
.\build\test_damage.exe .\src $env:TEMP\fdb-damage 1500

# Finding and recycling duplicates. The last one moves a few small files to the real Recycle Bin and removes them again
.\build\dupes\test_blake3.exe
.\build\dupes\test_scan.exe
.\build\dupes\test_engine.exe
.\build\dupes\test_recycle.exe
```

## CLI Usage

Without `-d`, every command uses `file-db.fdb` in the current folder if there is one, otherwise `%LOCALAPPDATA%\file-db\default.fdb`. The `FDB_PATH` environment variable overrides both.

To search a drive's index that the window made, name it: `-d index\D.fdb`. The window's latest changes, in `D.changes`, are not included.

**`index` replaces that whole file**, so use `-d` when indexing a single folder if you want to keep a whole-drive index.

```powershell
# 1a. Index an entire NTFS drive via direct MFT scan (run from an Admin shell)
.\build\fdb.exe index D:\

# 1b. Or index one folder into an index of its own (no Admin needed), and search that one
.\build\fdb.exe index -d projects.fdb D:\projects -x .git -x node_modules
.\build\fdb.exe -d projects.fdb -e pdf -l

# 2. Search full paths with PCRE2-JIT (-F normalizes \ to / for clean path regexes)
.\build\fdb.exe -F "src/(core|ui)/.*\.[ch]$"

# 3. Case-insensitive basename-only search with trigram & JIT timing telemetry (-inS)
.\build\fdb.exe -inS "^clang.*\.(exe|dll)$"

# 4. The 20 largest videos over 1 GB (no regex needed), then PDFs of 10-50 MB in one folder
.\build\fdb.exe -e "mp4,mkv,avi" -s ">1GB" --sort size -r -l -m 20
.\build\fdb.exe -e pdf -s "10mb-50mb" --in D:\books -l

# 5. The newest 20 pictures of the last month, with their sizes and dates
.\build\fdb.exe -d index\D.fdb -e "jpg,png" --modified "last 30 days" --sort modified -r -l -m 20

# 6. Inspect index size & metadata, or browse directories directly from mmap
.\build\fdb.exe info
.\build\fdb.exe ls D:\projects\src

# 7. Read an index through and report any damage
.\build\fdb.exe check
```

## Licence

Deep Drive and `file-db` are in the public domain under the [Unlicense](LICENSE). The components below are not covered by it.

## Third-party components

Regular expressions are matched by [PCRE2](https://github.com/PCRE2Project/pcre2), which is linked into both programs under its own licence, see [`third_party/pcre2`](third_party/pcre2/LICENCE.md).

Suggestions use [llama.cpp](https://github.com/ggml-org/llama.cpp) (MIT) and a model of your choice. Neither is included here.

File contents are compared by [BLAKE3](https://github.com/BLAKE3-team/BLAKE3), linked into `file-db.exe`. It may be used under [CC0](third_party/blake3/LICENSE_CC0) or the Apache License 2.0, see [`third_party/blake3`](third_party/blake3).
