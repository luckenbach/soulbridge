# Writes the WPA2 password into a generated header in the build directory (never in the
# source tree). It comes from $SOULBRIDGE_AP_PASS; if that is unset, the published default
# is used and a warning says so. Nothing is printed.
import os, sys
Import("env")
DEFAULT = "paythe1!"   # the release default, documented in the README
build = env.subst("$BUILD_DIR")
gen = os.path.join(build, "generated")
os.makedirs(gen, exist_ok=True)
header = os.path.join(gen, "ap_secret.h")
pw = os.environ.get("SOULBRIDGE_AP_PASS", "")
if not pw:
    sys.stderr.write("SOULBRIDGE_AP_PASS is not set: using the default Wi-Fi password from the README. "
                     "Export your own (8-63 printable characters) to change it.\n")
    pw = DEFAULT
if not (8 <= len(pw) <= 63) or any(c in pw for c in '"\\') or not pw.isprintable():
    sys.stderr.write("SOULBRIDGE_AP_PASS must be 8-63 printable chars without quotes/backslashes\n")
    env.Exit(1)
text = '#pragma once\n#define SOULBRIDGE_AP_PASS "%s"\n' % pw
old = open(header).read() if os.path.exists(header) else None
if old != text:
    fd = os.open(header, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "w") as f:
        f.write(text)
env.Append(CPPPATH=[gen])
