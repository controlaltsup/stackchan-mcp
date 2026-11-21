"""Inject FW_VERSION ("<git short hash> <build date>") into the build.

Falls back to the build date alone when git is not available. The hash gets
a "+" suffix when the working tree has uncommitted changes.
"""

import subprocess
from datetime import datetime

Import("env")  # noqa: F821 - SCons injects Import and the requested environment.


def git(*args):
    try:
        return subprocess.run(
            ["git", *args],
            cwd=env.subst("$PROJECT_DIR"),  # noqa: F821
            capture_output=True,
            text=True,
            timeout=10,
            check=True,
        ).stdout.strip()
    except Exception:
        return ""


short = git("rev-parse", "--short", "HEAD")
if short and git("status", "--porcelain", "--untracked-files=no"):
    short += "+"
stamp = datetime.now().strftime("%Y-%m-%d %H:%M")
version = f"{short} {stamp}" if short else stamp
env.Append(CPPDEFINES=[("FW_VERSION", env.StringifyMacro(version))])  # noqa: F821
print(f"FW_VERSION: {version}")
