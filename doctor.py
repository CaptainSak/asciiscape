#!/usr/bin/env python3
"""Asciiscape doctor / diagnostics.

Runs from the git checkout or the installed package (/usr/share/asciiscape/doctor.py,
wrapper /usr/bin/asciiscape-doctor). Prints a bounded human-readable report with
OK/WARN/FAIL lines, or JSON with --json. Exit code is 1 only when a FAIL is found.
"""
import argparse
import datetime
import json
import os
import shutil
import subprocess
import sys
import tempfile

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
# Checkout detection: the repo has native/ next to VERSION; the installed package
# ships VERSION in /usr/share/asciiscape but the engine lives in /usr/bin.
CHECKOUT = os.path.isdir(os.path.join(SCRIPT_DIR, "native")) and os.path.exists(
    os.path.join(SCRIPT_DIR, "VERSION"))
INSTALL_DIR = "/usr/share/asciiscape"
HOME = os.path.expanduser("~")
XDG_CONFIG = os.environ.get("XDG_CONFIG_HOME") or os.path.join(HOME, ".config")
CONFIG_DIR = os.path.join(XDG_CONFIG, "asciiscape")
GUI_CFG = os.path.join(XDG_CONFIG, "asciiscape_gui.json")
SPEC_PATH = os.path.join(CONFIG_DIR, "my_image.json")
ENGINE_CFG = os.path.join(CONFIG_DIR, "engine.json")
CACHE_DIR = os.path.join(os.path.expanduser("~/.cache"), "asciiscape")
MODEL_PATH = os.path.join(CACHE_DIR, "depth-anything-v2-small.onnx")
SERVICE_FILE = os.path.join(XDG_CONFIG, "systemd", "user", "asciiscape.service")
if CHECKOUT:
    ENGINE_PATH = os.path.join(SCRIPT_DIR, "native", "asciiscape-engine")
    LIB_PATH = os.path.join(SCRIPT_DIR, "wallpapers", "specs")
    PKGBUILD_PATH = os.path.join(SCRIPT_DIR, "PKGBUILD")
    VERSION_FILE = os.path.join(SCRIPT_DIR, "VERSION")
else:
    ENGINE_PATH = "/usr/bin/asciiscape-engine"
    LIB_PATH = os.path.join(INSTALL_DIR, "wallpapers", "specs")
    PKGBUILD_PATH = None
    VERSION_FILE = os.path.join(INSTALL_DIR, "VERSION")

if SCRIPT_DIR not in sys.path:
    sys.path.insert(0, SCRIPT_DIR)
try:
    import workspace_model as W
except Exception:  # pragma: no cover - doctor still reports a minimal fallback
    W = None


def run_cmd(cmd, timeout=6, env=None, input_text=None):
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout, env=env,
                           input=input_text)
        return r.returncode, (r.stdout or ""), (r.stderr or "")
    except FileNotFoundError:
        return 127, "", f"command not found: {cmd[0]}"
    except subprocess.TimeoutExpired:
        return 124, "", f"timeout after {timeout}s: {' '.join(map(str, cmd))}"
    except Exception as e:
        return 1, "", str(e)


def fmt_version_from_pkgbuild(path):
    try:
        with open(path, "r", errors="replace") as f:
            ver = rel = None
            for line in f:
                if line.startswith("pkgver="):
                    ver = line.strip().split("=", 1)[1]
                elif line.startswith("pkgrel="):
                    rel = line.strip().split("=", 1)[1]
        if ver and rel is not None:
            # pkgrel 1 matches the plain upstream version (e.g. 0.8.0); later
            # packaging revisions append -N so engine and package compare equal.
            return ver if rel == "1" else f"{ver}-{rel}"
    except OSError:
        pass
    return None


def engine_version_text(version_file=None, pkgbuild=None, engine=ENGINE_PATH):
    """Return (reported_version, expected_version, ok)."""
    rc, out, err = run_cmd([engine, "--version"], timeout=3)
    reported = None
    if rc == 0 and out.strip():
        toks = out.strip().split()
        reported = toks[-1] if toks else None
    expected = None
    try:
        if version_file and os.path.exists(version_file):
            expected = open(version_file).read().strip()
        elif pkgbuild:
            expected = fmt_version_from_pkgbuild(pkgbuild)
    except OSError:
        expected = None
    return reported, expected, bool(reported and (expected is None or reported == expected))


def check_version():
    reported, expected, ok = engine_version_text(VERSION_FILE, PKGBUILD_PATH, ENGINE_PATH)
    lines = [f"engine: {reported or 'not reported (engine --version failed)'}"]
    if expected:
        lines.append(f"expected: {expected}")
    rc, out, _ = run_cmd(["pacman", "-Q", "asciiscape"], timeout=4)
    if rc == 0:
        lines.append(f"package: {out.strip()}")
    else:
        lines.append("package: not installed via pacman (checkout or another install)")
    lines.append(f"engine path: {ENGINE_PATH}")
    lines.append(f"lib path: {LIB_PATH}")
    lines.append(f"spec path: {SPEC_PATH}")
    return {"name": "Version & paths", "status": "OK" if ok else "FAIL", "lines": lines}


def parse_engine_info(text):
    """Extract key facts from `asciiscape-engine --info` output (bounded)."""
    info = {"protocols": {}, "outputs": 0, "egl": "", "audio": ""}
    for raw in text.splitlines():
        line = raw.strip()
        if line.startswith("protocols:"):
            for tok in line.split(":", 1)[1].split():
                if "=" in tok:
                    k, v = tok.split("=", 1)
                    info["protocols"][k] = (v == "yes")
        elif line.startswith("outputs:"):
            try:
                info["outputs"] = int(line.split(":", 1)[1].strip())
            except ValueError:
                pass
        elif line.startswith("egl:") or line.startswith("gles:"):
            info["egl"] = (info["egl"] + ("; " if info["egl"] else "") + line).strip("; ")
        elif line.startswith("audio:"):
            info["audio"] = line.split(":", 1)[1].strip()
    return info


def check_session_info(engine=ENGINE_PATH, lib=LIB_PATH, spec=SPEC_PATH):
    dev = os.environ.get("WAYLAND_DISPLAY") or "(unset)"
    desk = os.environ.get("XDG_CURRENT_DESKTOP") or "(unset)"
    lines = [f"session: XDG_CURRENT_DESKTOP={desk} WAYLAND_DISPLAY={dev}"]
    cmd = [engine, "--lib", lib, "--info"]
    if os.path.exists(spec):
        cmd = [engine, "--spec", spec, "--lib", lib, "--info"]
    rc, out, err = run_cmd(cmd, timeout=8)
    if rc != 0:
        lines.append(f"engine --info failed (rc {rc}): {(err.strip() or out.strip())[:300]}")
        return {"name": "Session & compositor", "status": "FAIL", "lines": lines}, None
    info = parse_engine_info(out)
    lines.extend("  " + ln for ln in out.strip().splitlines()[:24])
    if not info["protocols"].get("zwlr_layer_shell_v1", False):
        lines.append("wrl-layer-shell is NOT advertised; wallpapers cannot be drawn on this compositor")
        status = "WARN"
    elif not info["protocols"].get("wl_compositor", False):
        status = "WARN"
    else:
        status = "OK"
    if len(out.strip().splitlines()) > 24:
        lines.append(f"  ... ({len(out.strip().splitlines()) - 24} more lines)")
    return {"name": "Session & compositor", "status": status, "lines": lines}, info


def check_layout(engine=ENGINE_PATH):
    rc, out, err = run_cmd([engine, "--print-layout"], timeout=6)
    lines = []
    if rc != 0:
        lines.append(f"engine --print-layout failed (rc {rc}): {(err.strip() or 'no output')[:200]}")
        return {"name": "Monitor layout", "status": "FAIL", "lines": lines}
    mons = W.parse_print_layout(out) if W else {}
    if not mons:
        lines.append(f"no outputs parsed from --print-layout: {out.strip()[:200]}")
        return {"name": "Monitor layout", "status": "WARN", "lines": lines}
    for name, m in mons.items():
        lines.append(f"engine: {name} x={m['x']:.1f} y={m['y']:.1f} w={m['w']:.1f} h={m['h']:.1f} mm")
    status = "OK"
    config_layouts = None
    try:
        if os.path.exists(SPEC_PATH):
            spec = json.load(open(SPEC_PATH))
            config_layouts = {x.get("name"): x for x in spec.get("layout", []) if isinstance(x, dict)}
    except Exception:
        config_layouts = None
    if config_layouts:
        mismatch = []
        for name, m in mons.items():
            c = config_layouts.get(name)
            if not c:
                mismatch.append(f"{name} missing from spec layout")
                continue
            for key in ("x", "y", "w", "h"):
                if abs(float(c.get(key, 0)) - m[key]) > 1.0:
                    mismatch.append(f"{name}.{key} spec={c.get(key)} engine={m[key]:.1f}")
        if mismatch:
            lines.extend("  mismatch: " + x for x in mismatch[:8])
            status = "WARN"
        else:
            lines.append("spec layout matches engine --print-layout")
    else:
        try:
            if os.path.exists(GUI_CFG):
                cfg = json.load(open(GUI_CFG))
                ml = cfg.get("monitor_layout") or {}
                for name, m in mons.items():
                    c = ml.get(name)
                    if not c:
                        lines.append(f"monitor_layout missing {name}")
                        status = "WARN"
                if ml:
                    lines.append(f"GUI config monitor_layout entries: {len(ml)}")
        except Exception:
            pass
    return {"name": "Monitor layout", "status": status, "lines": lines}


def check_audio(engine_pid=None):
    lines = []
    status = "OK"
    parec = shutil.which("parec")
    lines.append(f"parec: {parec or 'NOT FOUND (audio reactivity needs pipewire-pulse)'}")
    if not parec:
        status = "WARN"
    units = ("pipewire.service", "pipewire-pulse.service", "wireplumber.service", "pulseaudio.service")
    states = []
    for u in units:
        rc, out, _ = run_cmd(["systemctl", "--user", "is-active", u], timeout=3)
        st = out.strip() if rc == 0 else (out.strip() or "inactive")
        states.append(f"{u}={st}")
    lines.append("units: " + " ".join(states))
    rc, ps, _ = run_cmd(["ps", "-eo", "pid,ppid,comm,args"], timeout=4)
    if rc == 0:
        audio_procs = []
        parec_procs = []
        for ln in ps.splitlines():
            low = ln.lower()
            if any(k in low for k in ("pipewire", "pulseaudio", "wireplumber")):
                if "doctor.py" not in low and "ps -eo" not in low:
                    parts = ln.split(None, 3)
                    if len(parts) >= 4:
                        audio_procs.append(f"{parts[0]}:{parts[2]}")
            if "/parec" in low or parts_comm(ln) == "parec":
                parts = ln.split(None, 3)
                if len(parts) >= 4:
                    parec_procs.append(f"pid {parts[0]} ppid {parts[1]}")
        lines.append("audio processes: " + (", ".join(audio_procs[:12]) or "none"))
        if parec_procs:
            lines.append("parec children: " + ", ".join(parec_procs[:6]))
        else:
            lines.append("parec children: none running")
    if not any("=active" in s for s in states):
        status = "WARN"
    # engine --info audio line if available
    try:
        rc, out, _ = run_cmd([ENGINE_PATH, "--info"], timeout=8)
        if rc == 0:
            a = parse_engine_info(out).get("audio", "")
            if a:
                lines.append("engine: " + a)
    except Exception:
        pass
    return {"name": "Audio backend", "status": status, "lines": lines}


def parts_comm(line):
    p = line.split()
    return p[2] if len(p) >= 3 else ""


def check_clipboard():
    """GUI Copy Diagnostics clipboard tools. wl-clipboard (wl-copy/wl-paste) is
    the reliable clipboard path on Hyprland/Wayland; the GTK clipboard is only
    a fallback."""
    wl_copy = shutil.which("wl-copy")
    wl_paste = shutil.which("wl-paste")
    lines = [
        f"wl-copy: {wl_copy or 'NOT FOUND (install wl-clipboard for Copy Diagnostics)'}",
        f"wl-paste: {wl_paste or 'NOT FOUND (install wl-clipboard)'}",
    ]
    status = "OK" if (wl_copy and wl_paste) else "WARN"
    return {"name": "Clipboard tools", "status": status, "lines": lines}


def check_python_deps():
    lines = []
    status = "OK"
    req = [("gi", "PyGObject"), ("numpy", "numpy"), ("PIL", "Pillow")]
    for mod, label in req:
        try:
            m = __import__(mod)
            lines.append(f"{label}: {getattr(m, '__version__', 'present')}")
        except Exception as e:
            lines.append(f"{label}: MISSING ({e})")
            status = "FAIL"
    try:
        import gi
        gi.require_version("Gtk", "4.0")
        from gi.repository import Gtk
        gv = (Gtk.get_major_version(), Gtk.get_minor_version())
        lines.append(f"GTK: {gv[0]}.{gv[1]}")
        ok = W.gtk_version_supported(gv[0], gv[1]) if W else gv >= (4, 10)
        if not ok:
            lines.append("GTK < 4.10 (FileDialog/ColorDialogButton require 4.10+)")
            status = "FAIL"
    except Exception as e:
        lines.append(f"GTK4: unavailable ({e})")
        status = "FAIL"
    try:
        import onnxruntime
        lines.append(f"onnxruntime: {getattr(onnxruntime, '__version__', 'present')}")
    except Exception:
        lines.append("onnxruntime: not installed (optional; install python-onnxruntime-cpu with: sudo pacman -S python-onnxruntime-cpu)")
        if status == "OK":
            status = "WARN"
    return {"name": "Python deps & GTK", "status": status, "lines": lines}


def check_depth():
    lines = [f"cache dir: {CACHE_DIR}"]
    status = "OK"
    if not os.path.isdir(CACHE_DIR):
        lines.append("cache dir does not exist yet (created on first depth generation)")
        status = "WARN"
    model = MODEL_PATH
    if os.path.exists(model):
        size = os.path.getsize(model)
        try:
            import depth_ai as _DA
            ok, reason = _DA.verify_model_file(model)
        except Exception as e:  # pragma: no cover - defensive for partial installs
            ok, reason = False, str(e)
        if ok:
            lines.append(f"model: {model} ({size} bytes, sha256 ok)")
        else:
            lines.append(f"model: {model} ({size} bytes) INVALID ({reason}); it will be removed and re-downloaded on next use")
            status = "WARN"
    else:
        lines.append(f"model: missing at {model} (downloads on first AI depth use; needs network)")
        status = "WARN"
    n_cache = 0
    try:
        if os.path.isdir(CACHE_DIR):
            n_cache = sum(1 for f in os.listdir(CACHE_DIR) if f.startswith("depth_") and f.endswith(".png"))
    except OSError:
        pass
    lines.append(f"cached depth maps: {n_cache}")
    return {"name": "Depth model & cache", "status": status, "lines": lines}


def check_service():
    lines = []
    status = "OK"
    if not os.path.exists(SERVICE_FILE):
        lines.append(f"user unit: not installed at {SERVICE_FILE} (enable Start service in the GUI)")
        status = "WARN"
        return {"name": "Systemd user service", "status": status, "lines": lines}
    lines.append(f"unit file: {SERVICE_FILE}")
    rc, out, _ = run_cmd(["systemctl", "--user", "is-active", "asciiscape.service"], timeout=3)
    active = (out.strip() == "active") or rc == 0 and out.strip().startswith("active")
    lines.append(f"is-active: {out.strip() or 'unknown'}")
    rc, out, _ = run_cmd(["systemctl", "--user", "is-enabled", "asciiscape.service"], timeout=3)
    lines.append(f"is-enabled: {out.strip() or 'unknown'}")
    try:
        unit = open(SERVICE_FILE).read()
        after = next((ln.strip() for ln in unit.splitlines() if ln.startswith("After=")), "")
        if after:
            lines.append(after)
        exec_line = next((ln.strip() for ln in unit.splitlines() if ln.startswith("ExecStart=")), "")
        if exec_line:
            lines.append(exec_line[:200])
            exe = exec_line.split("=", 1)[1].split()[0] if exec_line.split("=", 1)[1].split() else ""
            if exe and os.path.realpath(exe) != os.path.realpath(ENGINE_PATH):
                lines.append(f"WARN: unit engine {exe} != current {ENGINE_PATH}")
                status = "WARN"
            elif exe and os.path.exists(exe):
                rc2, out2, _ = run_cmd(["systemctl", "--user", "show", "-p", "MainPID", "--value",
                                        "asciiscape.service"], timeout=3)
                try:
                    pid = int(out2.strip())
                except ValueError:
                    pid = 0
                if active and pid > 0 and W:
                    try:
                        stat = open(f"/proc/{pid}/stat").read()
                        btime = 0.0
                        for ln in open("/proc/stat"):
                            if ln.startswith("btime "):
                                btime = float(ln.split()[1]); break
                        clk = float(os.sysconf("SC_CLK_TCK"))
                        epoch = W.parse_proc_start_epoch(stat, btime, clk)
                        if W.service_binary_is_stale("active", os.path.getmtime(exe), epoch):
                            lines.append("service is running an older engine binary than installed (restart/reload)")
                            status = "WARN"
                    except Exception:
                        pass
    except OSError as e:
        lines.append(f"cannot read unit: {e}")
        status = "WARN"
    return {"name": "Systemd user service", "status": status, "lines": lines}


def check_spec_render(engine=ENGINE_PATH, lib=LIB_PATH, spec=SPEC_PATH):
    lines = []
    if not os.path.exists(spec):
        return {"name": "Live spec & test render", "status": "WARN",
                "lines": [f"spec not found: {spec} (launch the GUI once)"]}
    try:
        json.load(open(spec))
        lines.append(f"spec: {spec} (valid JSON)")
    except Exception as e:
        return {"name": "Live spec & test render", "status": "FAIL",
                "lines": [f"spec JSON invalid: {e}"]}
    fd, out_png = tempfile.mkstemp(prefix="asciiscape_doctor_", suffix=".png")
    os.close(fd)
    try:
        rc, out, err = run_cmd([engine, "--spec", spec, "--lib", lib, "--snapshot", out_png,
                                "--size", "320x180", "--seconds", "0.1"], timeout=15)
        ok = rc == 0 and os.path.exists(out_png) and os.path.getsize(out_png) > 0
        if ok:
            lines.append(f"headless test render: OK ({os.path.getsize(out_png)} bytes)")
        else:
            lines.append(f"headless test render FAILED (rc {rc}): {(err.strip() or out.strip())[:300]}")
        return {"name": "Live spec & test render", "status": "OK" if ok else "FAIL", "lines": lines}
    finally:
        try:
            os.unlink(out_png)
        except OSError:
            pass


def check_journal():
    rc, out, err = run_cmd(["journalctl", "--user", "-u", "asciiscape.service", "-b", "-p", "err",
                            "-n", "15", "--no-pager"], timeout=6)
    if rc != 0:
        msg = (err.strip() or out.strip() or "journalctl unavailable")[:200]
        return {"name": "Recent service journal errors", "status": "WARN",
                "lines": [msg]}
    lines = [ln for ln in out.strip().splitlines() if ln.strip() and "-- No entries --" not in ln]
    if not lines:
        return {"name": "Recent service journal errors", "status": "OK", "lines": ["no error-level entries this boot"]}
    lines = lines[-15:]
    status = "WARN"
    return {"name": "Recent service journal errors", "status": status,
            "lines": [f"{len(lines)} error-level line(s) this boot:"] + ["  " + ln[:240] for ln in lines]}


def collect_report(engine=ENGINE_PATH, lib=LIB_PATH):
    sections = []
    sections.append(check_version())
    sess, _ = check_session_info(engine, lib)
    sections.append(sess)
    sections.append(check_layout(engine))
    sections.append(check_audio())
    sections.append(check_python_deps())
    sections.append(check_clipboard())
    sections.append(check_depth())
    sections.append(check_service())
    sections.append(check_spec_render(engine, lib))
    sections.append(check_journal())
    counts = {"OK": 0, "WARN": 0, "FAIL": 0}
    for s in sections:
        counts[s["status"]] = counts.get(s["status"], 0) + 1
    return {
        "generated_at": datetime.datetime.now().isoformat(timespec="seconds"),
        "version": None,
        "sections": sections,
        "summary": counts,
    }


def render_text(report):
    out = ["Asciiscape Doctor"]
    for s in report.get("sections", []):
        out.append(f"[{s['status']}] {s['name']}")
        for ln in s.get("lines", []):
            out.append("  " + ln)
    sm = report.get("summary", {})
    out.append(f"Summary: OK={sm.get('OK', 0)} WARN={sm.get('WARN', 0)} FAIL={sm.get('FAIL', 0)}")
    return "\n".join(out)


def main(argv=None):
    ap = argparse.ArgumentParser(description="Asciiscape diagnostics")
    ap.add_argument("--json", action="store_true", help="emit JSON")
    ap.add_argument("--engine", default=ENGINE_PATH)
    ap.add_argument("--lib", default=LIB_PATH)
    args = ap.parse_args(argv)
    report = collect_report(args.engine, args.lib)
    if args.json:
        print(json.dumps(report, indent=1))
    else:
        print(render_text(report))
    return 1 if report["summary"].get("FAIL", 0) else 0


if __name__ == "__main__":
    sys.exit(main())
