---
name: GPU or compositor report
about: Report rendering, layout, driver or compositor behaviour
labels: bug
---

## Summary

## Environment
- Asciiscape version (`asciiscape-engine --version` and package version):
- Compositor and version (`hyprctl version`, `swaymsg -t get_version`, `niri msg version`, `labwc -V` or `wayfire -v`):
- Distro and kernel (`/etc/os-release`, `uname -r`):
- GPU and PCI details (`lspci -nnk | grep -A3 -Ei 'vga|3d|display'`):
- Driver version (`nvidia-smi --query-gpu=driver_version --format=csv,noheader` on NVIDIA; Mesa or EGL vendor otherwise):
- Display layout and scale (`asciiscape-engine --print-layout`, scale and transform, mixed-DPI or multi-monitor setup):
- Launch mode (editor **Start**, or **Start service** / user unit, with `systemctl --user cat asciiscape.service`):

## Doctor output
Paste the full `asciiscape-doctor` output (or `asciiscape-doctor --json`):

```
<paste here>
```

## Engine info
Paste the full `asciiscape-engine --info` output, including `session:`, `protocols:`, `outputs:`, `egl:`, `gles:`, `audio:`, `spec:` and `stats:` lines:

```
<paste here>
```

## Steps to reproduce
1.
2.
3.

Note whether a fullscreen window or automatic fullscreen pause was involved.

## Expected vs actual behavior

## Journal and logs
Paste `journalctl --user -u asciiscape.service -b -n 200 --no-pager` and any engine stderr:

```
<paste here>
```

## Screenshots or extra logs if relevant
Optional: `eglinfo -B` or `es2_info` output.

Reports from AMD (RADV) and Intel (iris) systems are welcome.
