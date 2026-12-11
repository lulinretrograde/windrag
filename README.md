# windrag

Hold the Windows key and left-drag anywhere inside a window to move it, like
Alt/Super-drag on Linux desktops.

- Drop at the left/right edge to snap to that half, in a corner for a quarter,
  at the top to maximize. Snapping goes through Windows' own Win+arrow
  shortcuts, so Snap Assist and size restore work as usual.
- Dragging a maximized or snapped window restores its normal size.
- Releasing Win after a drag does not open the Start menu.

Quit with **Ctrl+Alt+Win+Q**.

## Footprint

Plain C against the Win32 API, no C runtime, ~8 KB executable, ~1 MB private
memory, 0% CPU when idle. The Win key is watched through Raw Input; the
low-level mouse hook is only installed while Win is held, so normal mouse input
never passes through the program.

## Build

Needs the Visual Studio Build Tools (MSVC).

```
build.cmd
```

## Autostart

Put a shortcut to `windrag.exe` in `shell:startup`.

## Limitations

Windows does not let a normal process move windows of elevated (admin)
programs. Run windrag as administrator if you need that.

# MacOS version  
To have equivalent functionality on MacOS use the hidden setting
```
defaults write -g NSWindowShouldDragOnGesture -bool true
```
then restart your apps.
