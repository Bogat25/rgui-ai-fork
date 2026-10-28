# Setting up the RGui AI assistant on a pendrive

This is the detailed Windows setup guide for the independent RGui AI hard fork.
Start at the [repository README](../../../../README.md) or
[documentation index](../../../../docs/README.md) for current public guidance.
Build paths and drive letters below are examples.

Written for the person assembling the stick. Do this once, on a machine
where you can download files and run a build; afterwards the stick works
offline on any Windows 10/11 x64 machine that lets you run a program
from removable media.

## 1. What goes where

```
E:\
├── Start-R.cmd                       copied from R\ai\Start-R.cmd
├── work\                             created on first run
└── R\                                R_HOME: the R you build below
    ├── bin\x64\Rgui.exe
    ├── etc\Rai.conf                  settings for the assistant
    └── ai\
        ├── system_prompt.txt         standing instructions
        ├── context\                  your course material
        ├── llama\                    llama-server.exe and its DLLs
        └── models\                   the model and its picture reader
```

`ai\` is created by the build, with `system_prompt.txt` and
`context\README.txt` in it. You fill `llama\`, `models\` and `context\`.

Budget on a 128 GB stick: R about 300 MB, llama.cpp about 60 MB, the
model 2.7 GB and its picture reader 0.7 GB. Everything else is free
space.

## 2. Build it: the pipeline

Everything from here to a finished pendrive is automated by `rgui.cmd`
in the repository root (a wrapper around `rgui.ps1` that does not depend
on the PowerShell execution policy). It needs Rtools45 installed and
about 15 GB free on the build drive; nothing else, and no administrator
rights. No `MkRules.local` is needed with Rtools45.

```
rgui doctor           what is installed, downloaded and built
rgui fetch            Tcl/Tk bundle, llama.cpp, the model and its picture
                      reader (3.4 GB, SHA-256 checked, resumable)
rgui full             build R, base and recommended packages
rgui test -Real -Gui  every test there is, see below
rgui package          assemble the stick layout in D:\rgui-build\dist
rgui deploy -Drive E: copy it onto the stick
rgui installer -Offline build RGui-AI-<version>-offline-setup.exe with both models
rgui split            both models in 500 MB pieces, for copying by hand
```

The build happens in `D:\rgui-build\tree`, not in the repository:
R's makefiles do not cope with spaces in paths, and it keeps the
repository clean. Only files you changed are copied across, so builds
after the first are incremental. Use `-BuildRoot` to build elsewhere.

### The edit-build-run loop

```
rgui dev              sync, rebuild R.dll + the .exe files, start Rgui
rgui test             compile check with -Werror + unit and protocol tests
```

`dev` takes seconds after the first full build. It closes any Rgui or
llama-server started from the build tree first, because a running Rgui
keeps R.dll locked. It starts Rgui with a throwaway home in
`D:\rgui-build\devhome`, so your own R settings are not involved.

`quick` (inside `dev`) rebuilds the core libraries and `R.dll`. After
editing anything outside `src/gnuwin32` and `src/main` (a base package,
say), use `rgui full` instead; it is incremental too.

### Tests

| Command | What it proves | Time |
|---|---|---|
| `rgui test` | `aichat.c` compiles warning-free with the production flags; JSON, SSE, chunked HTTP, the `<think>` filter, Stop and a missing server behave; captured real `llama-server` output parses correctly; on real RichEdit controls, Markdown renders without its markup, emoji and characters Consolas lacks get fonts that have them, typed or set text in any script arrives whole; while an answer streams, a transcript scrolled up stays where it is, a selection is kept, and nothing is written while the mouse button is down in it; pictures are scaled and encoded (JPEG for photos), go into the request before the question, stay for follow-ups up to 4 per request and are left out without the picture reader; the model and the picture reader download in one go, or the reader alone; both are joined from pieces without a download, checked, and their pieces removed, while a missing or damaged piece, or Stop, keeps them all; in the transcript (msftedit's RichEdit) a sent picture shows as a thumbnail that a click opens; the strip of attached pictures opens one on a click and removes one with its x | ~10 s |
| `rgui test -Real` | `aichat.c` starts the real `llama-server` itself (with the picture reader), the model loads, answers with a fenced code block, reads the number in a picture, and the server is stopped again | ~1 min |
| `rgui test -Gui` | drives the built `Rgui.exe` through window messages: keyboard shortcut, panel, all buttons, hide/show/close, Copy code, To editor, R running console code **while** the model answers, the first-run download offer and the download itself, a missing model failing politely, the panel's full menu bar and menu-independent Ctrl+T, the Attach menu, answers without code (reported, clipboard untouched), To editor into an already open script, a question in Hungarian, Greek, Chinese and emoji reaching the transcript unchanged, answers shown without their Markdown code fences, Attach > Current plot sending the plot itself even with the panel covering it (checked by its colours, as the fake server received it), a click on an attached thumbnail opening it, a follow-up still carrying the picture, a screenshot pasted from the clipboard, its x and Remove pictures, the real model recognising a boxplot, and `llama-server` dying with Rgui | ~3–4 min |
| `rgui test -Installer -Offline` | compiles a separate installer identity, installs into a folder containing spaces, verifies model hashes and local text/picture inference, starts RGui, checks upgrade preservation, and uninstalls while retaining work and custom models | several minutes |

When something fails, the script prints the first error lines of the
build log (usually the cause) and the log's path.

`test -Gui` opens and closes real RGui windows and sends them menu
commands, clicks and text. Leave them alone while it runs: a click or a
keystroke of your own changes what the test sees. It borrows the
clipboard for the Copy code check and puts your text back afterwards.

### What the build changes

| File | Change |
|---|---|
| `src/gnuwin32/aichat.c`, `aichat.h` | new, the whole feature |
| `src/gnuwin32/aiimage.c`, `aiimage.h` | new, pictures: files, the clipboard, scaling and encoding (GDI+), the picture window and the strip of attached pictures |
| `src/gnuwin32/aiplot.c` | new, reads a plot from its windows() device, as `savePlot()` does |
| `src/gnuwin32/rui.c` | registers the menu-independent Ctrl+T shortcut |
| `src/gnuwin32/system.c` | one call to `aichat_shutdown()` on exit |
| `src/gnuwin32/Makefile` | the three files in `CSOURCES`; `-lws2_32 -lwinhttp -lbcrypt -lgdiplus` |
| `src/gnuwin32/Rdll.hide` | keeps the new symbols out of R.dll's exports |
| `src/gnuwin32/fixed/Makefile` | installs `ai\` |
| `src/gnuwin32/fixed/etc/Rai.conf` | new, the settings file |
| `src/gnuwin32/fixed/ai/` | new, templates |

## 3. Doing it by hand

Only needed without the pipeline. With Rtools45's toolchain first on
`PATH`, `TAR=/usr/bin/tar` and `TAR_OPTIONS=--force-local`, unzip the
Tcl/Tk bundle from CRAN's Rtools45 files page into the source root, run
`sh tools/link-recommended`, then in `src/gnuwin32` run `make -j all`
and **afterwards, separately,** `make -j recommended`: started together
under `-j`, the second races the first and fails.

Then put a llama.cpp Windows CPU build (`llama-<build>-bin-win-cpu-x64.zip`
from its GitHub releases; **all** the DLLs next to `llama-server.exe`)
into `R\ai\llama\`, and `Qwen3.5-4B-Q4_K_M.gguf` from
`unsloth/Qwen3.5-4B-GGUF` on Hugging Face into `R\ai\models\`, with
`mmproj-F16.gguf` from the same page saved there as
`Qwen3.5-4B-mmproj-F16.gguf` (the picture reader).
Check the server once with `R\ai\llama\llama-server.exe --version`.

## 4. Releases

Complete the [SourceForge setup](../../../../release/SOURCEFORGE.md) first.
The owner then pushes a unique version tag to build and publish the installer:

```
git tag v0.1.1
git push origin v0.1.1
```

`.github/workflows/release.yml` then installs Rtools45 and Inno Setup
(both pinned to a version and a SHA-256), runs `rgui fetch`, `full`,
`test`, `installer -Offline` and `test -Installer -Offline` on a Windows runner.
A Linux job uploads `RGui-AI-0.1.1-offline-setup.exe` to SourceForge, verifies
its public mirror copy, selects the stable default, and removes superseded
files in that release channel. GitHub's "RGui AI 0.1.1" release contains
download links and the checksum. A tag such as `v0.2.0-rc.1` becomes a
pre-release. A tag that does not look like `v1.2.3` is rejected before
anything is built. **Actions > release > Run workflow** builds and tests
without publishing; the installer is then an artifact of the run.

The full assistant GUI suite remains a local desktop check. Hosted installer
checks include a small real-model text/picture smoke test. Run
`rgui test -Real -Gui` locally before tagging.

To rehearse the whole workflow first, without pushing anything:

```
python packaging/ci-dryrun.py --pwsh <path to pwsh.exe> --rtools D:/rtools45
```

It runs every step of the build job the way GitHub's runner does (under
PowerShell 7, from a clean copy of the last commit, in an empty build
folder) and stops at the first failure with its log. It needs PyYAML and
PowerShell 7; the portable PowerShell zip will do.

The installer is not code-signed, so Windows SmartScreen warns the first
time; *More info > Run anyway*.

## 5. The model

The complete SourceForge offline installer includes both the model and picture
reader. It needs no model download after installation. The optional slim
installer omits them. When the assistant opens without them, RGui offers to
download both files (3.4 GB in all). An
install that already has the model is offered the picture reader alone
(0.7 GB) the next time the panel opens; saying no keeps the assistant
text-only and asks again when a picture is attached. The download runs in the background (R stays usable, the
status line shows progress, Stop pauses it), continues where it stopped
if interrupted, uses the machine's proxy settings, and the file is only
used once its SHA-256 matches the one in `Rai.conf`. After that,
everything works offline. `model_url =` (empty) in `Rai.conf` turns the
offer off; the model can then be copied into `R\ai\models\` by hand.

On a computer without internet, the slim installer and the models in pieces
can be used instead. `rgui split` writes `ILA_1.jpg` to `ILA_7.jpg` into
`<BuildRoot>\pieces`. Together they hold the model's bytes, then the picture
reader's. Each piece is 500 MB except the last; `-PieceMB` changes the size.
Only the names say `.jpg`; picture viewers cannot open them. Copy the pieces,
with their names unchanged, into `R\ai\models\` and open the assistant.
RGui joins them in the background without asking, and the status line shows
progress; Stop cancels. `model_bytes` and `vision_bytes` say where one file
ends and the next begins. Each file is checked against `model_sha256` or
`vision_sha256` before either is used; then the pieces are deleted. The drive
needs room for the joined files while the pieces are still there. If a piece
is missing, incomplete or damaged, RGui reports it, keeps all the pieces, and
puts nothing in place.

Qwen3.5-4B Q4_K_M is 2.7 GB on disk and needs roughly 3.5–4 GB of RAM at
`ctx_size = 8192`; the picture reader adds about 1.6 GB while the
assistant runs, about 5 GB in all, which is comfortable on a 16 GB
machine. `vision = no` in `Rai.conf` leaves the reader out. If you use a
file with a different name, point `model =` in `R\etc\Rai.conf` at it.

Expect something like 5–12 tokens per second on an i5 with no GPU: a
paragraph of explanation plus a short code block takes well under a
minute. The first load after plugging the stick in is the slow part,
because 3.4 GB has to come off USB.

### Pictures

Reading a picture is the slow part on a CPU: the model looks at it
before it writes anything. Measured on a 13th-generation i7 limited to
4 threads, a plot took 11 s and an error screenshot 7 s at the default
`image_max_tokens = 256`; on an older i5, expect 20–30 s. Text-only
answers are as fast as before. Plots are taken from the graphics
device's own bitmap, as `savePlot()` does, so the plot window may be
covered by the panel or anything else. Pictures stay in the
conversation for follow-up questions (at most 4 per request); llama.cpp
reuses what it has already read of them, so a follow-up costs little
extra.

## 6. Add the course material

Put the assignment brief, the lecturer's notes, the house reporting
style and a few worked examples into `E:\R\ai\context\` as UTF-8 `.md`
or `.txt` files. `context\README.txt` explains how they are selected and
suggests a naming scheme. Edit `E:\R\ai\system_prompt.txt` if the course
has standing rules that apply to every answer.

No indexing step, no restart: edit a file, ask the next question.

## 7. First run

1. Copy `E:\R\ai\Start-R.cmd` to `E:\Start-R.cmd`.
2. Double-click it. RGui opens exactly as it always does.
3. **Ctrl+T** opens or closes the assistant; it always starts closed.
4. Without the model, RGui offers to download it with its picture
   reader (3.4 GB, once). Say Yes and keep working in R; the status line
   shows the progress.
5. The status line then says `Loading the model...` for a minute or two
   the first time, then `Ready.`
6. Ask something, in any language: accents, Greek, maths symbols,
   Chinese and emoji all type, paste and display. Answers appear
   formatted as they arrive: code in grey boxes, `inline code`, bold,
   bullets. Text pastes without rich formatting; pasted screenshots become
   picture attachments.
   **Attach** (in the panel's menu bar) adds your last
   console error, your current script or recent console output to the
   question, where you can edit it before sending. It also takes
   pictures: **Current plot** (the plot window as R drew it), **Picture
   file...**, or **Picture from the clipboard**; Ctrl+V of a screenshot
   (Windows+Shift+S) or of picture files copied in Explorer does the
   same. Attached pictures show as thumbnails above the question box:
   click one to open it full size, or its x to remove it (**Remove
   pictures** drops them all). Once sent, each shows as a thumbnail in the
   conversation; click it to open it again. A picture with no question
   asks what it shows. The picture window resizes freely; Esc closes it.
7. Use **Copy code**, or **To editor**, which inserts the code at the
   cursor of the script you have open (Ctrl+Z undoes it) or opens a new
   one. Answers without a code block are reported rather than copied.
   Run the code yourself.
8. Ctrl+T again hides the panel, also from inside it. Ctrl+T once more
   brings it back with the conversation intact.

## 8. If something goes wrong

The model server runs in a separate process. The console, editor, graphics,
and packages remain available during model operations.

| Status line says | Do this |
|---|---|
| `The model server was not found` | Check `server_exe` in `etc\Rai.conf` and that `llama-server.exe` really is in `ai\llama\`. |
| `Not enough free space for the AI model` | The drive needs 3.4 GB free, 0.7 GB for the picture reader alone (less if part of the download is already there). |
| `Pictures need the picture reader ...` | `vision_model` in `etc\Rai.conf` points at a file that is not there and there is no `vision_url` to fetch it from. |
| `No plot window is open` | Attach > Current plot needs an open R graphics window; draw a plot first. |
| A picture answer takes long | Normal on a CPU (see 5, Pictures). Lower `image_max_tokens` (128) for speed, raise it for small text. |
| `Could not reach the download server` | No internet, or a proxy Windows does not know about. Open the assistant again later: the download continues where it stopped. |
| `The download was damaged (checksum mismatch)` | The partial file was deleted; open the assistant again to download it afresh. A persistent mismatch means `model_url` and `model_sha256` in `Rai.conf` do not belong together. |
| `The model file was not found` | Check `model` in `etc\Rai.conf` against the actual filename in `ai\models\`. |
| `The model server stopped while starting: ...` | The rest of the line is the server's own error. An `invalid argument` means an option in `extra_args` that this llama.cpp does not know. The full output is in `%TEMP%\rgui-llama-server.log`. |
| `The model server exited unexpectedly` | It died without printing an error. Run `llama-server.exe` by hand from a command prompt with the same `-m` argument and read its output. Usually a missing DLL or a corrupt download. |
| `The model did not become ready within ...` | A slow stick. Raise `startup_timeout`. With llama.cpp b11153, `extra_args = --load-mode none` reads the model into RAM up front, which can help on slow USB sticks. |
| `Could not connect to the model server` | Something else is on port 8713. Change `port` in `etc\Rai.conf`. |
| Nothing happens when pressing the shortcut | `enabled = no` in `etc\Rai.conf`, or the file has a typo. Delete it to fall back to the defaults. |

To turn the whole feature off, set `enabled = no`. The shortcut becomes
inactive and no assistant panel or model process starts.

## 9. What it does not do

- It does not run code for you. Ever. You copy it and run it yourself.
- Inference talks to the local loopback server, using model files on disk.
  Initial/resumed downloads contact the configured model hosts; R and user
  packages have their own network behavior.
- It does not learn. The course material is re-read from disk on every
  question; there is no training and no memory between sessions beyond
  the conversation in the open panel.
