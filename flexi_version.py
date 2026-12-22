# Says which source tree an image came from: my_plugin.c reports it in $I as [BUILD:...], and
# flexi_script.py puts it in the .uf2 file's name.
#   branch@commit   '+' after the commit: the main repo has uncommitted changes
#   mods-xxxxxx     hash of the local edits inside the submodules, which no commit records
#   the environment's custom_version_suffix, if it has one
import hashlib
import os
import re
import subprocess

Import("env")

root = env.subst("$PROJECT_DIR")


def git(*args, cwd=root):
    try:
        return subprocess.run(("git",) + args, cwd=cwd, capture_output=True, check=True).stdout
    except (OSError, subprocess.CalledProcessError):
        return b""


branch = git("rev-parse", "--abbrev-ref", "HEAD").decode().strip() or "nogit"
commit = git("rev-parse", "--short=7", "HEAD").decode().strip() or "unknown"
if git("status", "--porcelain", "--untracked-files=no", "--ignore-submodules=dirty").strip():
    commit += "+"

mods = hashlib.sha1()
for line in git("config", "-f", ".gitmodules", "--get-regexp", "path").decode().splitlines():
    mods.update(git("diff", "--no-ext-diff", "--no-color", "--src-prefix=a/", "--dst-prefix=b/", "HEAD",
                    cwd=os.path.join(root, line.split()[1])))

version = "%s@%s mods-%s" % (branch, commit, mods.hexdigest()[:6])
suffix = env.GetProjectOption("custom_version_suffix", "")
if suffix:
    version += " " + suffix
env["FLEXI_VERSION"] = re.sub(r"[^A-Za-z0-9._+-]+", "-", version)

# A header, not a -D: only the file that includes it is rebuilt when the version changes.
folder = os.path.join(env.subst("$BUILD_DIR"), "version")
header = os.path.join(folder, "flexi_version.h")
text = '#define FLEXI_VERSION "%s"\n' % version
os.makedirs(folder, exist_ok=True)
if not os.path.exists(header) or open(header).read() != text:
    with open(header, "w") as f:
        f.write(text)
env.Append(CPPPATH=[folder])
print("Version: " + version)
