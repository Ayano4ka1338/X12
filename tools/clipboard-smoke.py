#!/usr/bin/python3
"""Exercise native X11 and Wayland selections inside an isolated X12 session."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

TEXT = "Привет из X12 ✓"


def wayland(action, path):
    import gi
    gi.require_version("Gtk", "3.0")
    gi.require_version("Gdk", "3.0")
    from gi.repository import Gdk, GdkPixbuf, GLib, Gtk

    window = Gtk.Window()
    window.show_all()
    clipboard = Gtk.Clipboard.get(Gdk.SELECTION_CLIPBOARD)
    result = []

    def transfer():
        if action == "read":
            if path:
                offer = clipboard.wait_for_contents(Gdk.Atom.intern("image/png", False))
                result.append(offer is not None and offer.get_data() == path.read_bytes())
            else:
                result.append(clipboard.wait_for_text() == TEXT)
            Gtk.main_quit()
        else:
            if path:
                clipboard.set_image(GdkPixbuf.Pixbuf.new_from_file(str(path)))
            else:
                clipboard.set_text(TEXT, -1)
            Gdk.Display.get_default().sync()
            print("ready", flush=True)
        return False

    GLib.timeout_add(350, transfer)
    Gtk.main()
    if result != [True]:
        raise RuntimeError("incorrect Wayland clipboard data")


def session():
    if os.environ.get("DISPLAY") != os.environ["X12_NATIVE_DISPLAY"]:
        raise RuntimeError("expected an isolated X12 display")
    path = Path(os.environ["XDG_RUNTIME_DIR"]) / "test.png"
    subprocess.run(["convert", "-size", "800x600", "xc:", "+noise", "Random",
                    "-depth", "8", str(path)], check=True)
    for image in (False, True):
        data = path.read_bytes() if image else TEXT.encode()
        xclip = ["xclip", "-selection", "clipboard", "-target",
                 "image/png" if image else "UTF8_STRING"]
        client = [sys.executable, __file__]
        extra = [str(path)] if image else []
        subprocess.run(xclip + ["-in"], input=data, check=True)
        subprocess.run(client + ["read", *extra], check=True, timeout=6)
        owner = subprocess.Popen(client + ["write", *extra], stdout=subprocess.PIPE)
        try:
            if owner.stdout.readline() != b"ready\n":
                raise RuntimeError("Wayland client failed to copy")
            time.sleep(.1)
            content = subprocess.check_output(xclip + ["-out"], timeout=6)
            if image:
                subprocess.run(["compare", "-metric", "AE", str(path), "png:-", "null:"],
                               input=content, check=True)
            elif content != data:
                raise RuntimeError("incorrect X11 clipboard data")
        finally:
            owner.terminate()
            owner.wait()
    path.with_suffix(".ok").touch()


if __name__ == "__main__":
    if len(sys.argv) == 1:
        with tempfile.TemporaryDirectory() as runtime:
            env = dict(os.environ, XDG_RUNTIME_DIR=runtime, GDK_BACKEND="wayland")
            env.pop("WAYLAND_DISPLAY", None)
            env.pop("WAYLAND_SOCKET", None)
            subprocess.run(["xvfb-run", "-a", "./startx12", "--", "dbus-run-session", "--",
                            sys.executable, str(Path(__file__).resolve()), "session"],
                           env=env, timeout=25, check=True)
            if not (Path(runtime) / "test.ok").exists():
                raise RuntimeError("clipboard test did not complete")
            print("X11 ↔ Wayland clipboard OK")
    elif sys.argv[1] == "session":
        session()
    else:
        wayland(sys.argv[1], Path(sys.argv[2]) if len(sys.argv) > 2 else None)
