# PlatformIO installs path entries in lib_deps (USB_DEVICE/App, LwIP, ...) as copies in .pio/libdeps and never
# refreshes them, so after a sync or an edit the old code is compiled without a word. Bring the copies up to date.
import filecmp
import json
import os
import shutil

Import("env")

root = env.subst("$PROJECT_DIR")
deps = env.subst("$PROJECT_LIBDEPS_DIR/$PIOENV")
OWN = {".piopm", "library.json"}  # PlatformIO's own files in a copy


def files(top):
    return {os.path.relpath(os.path.join(d, f), top) for d, _, names in os.walk(top) for f in names}


for name in sorted(os.listdir(deps)) if os.path.isdir(deps) else []:
    copy = os.path.join(deps, name)
    try:
        with open(os.path.join(copy, ".piopm")) as f:
            uri = json.load(f)["spec"]["uri"] or ""
    except (OSError, ValueError, KeyError):
        continue
    if not uri.startswith("file://"):
        continue
    source = os.path.join(root, uri[7:])
    if not os.path.isdir(source):
        continue
    # A folder holding nothing but one folder is installed as that folder's contents
    entries = os.listdir(source)
    if len(entries) == 1 and os.path.isdir(os.path.join(source, entries[0])):
        source = os.path.join(source, entries[0])

    wanted = files(source)
    for rel in sorted(wanted):
        a, b = os.path.join(source, rel), os.path.join(copy, rel)
        if not os.path.exists(b) or not filecmp.cmp(a, b, shallow=False):
            os.makedirs(os.path.dirname(b), exist_ok=True)
            shutil.copyfile(a, b)
            print("libdeps: refreshed %s/%s" % (name, rel))
    for rel in sorted(files(copy) - wanted):
        if rel not in OWN:
            os.remove(os.path.join(copy, rel))
            print("libdeps: removed %s/%s" % (name, rel))
