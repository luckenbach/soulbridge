# Gzips web/index.html into a PROGMEM byte array header in the build directory.
import gzip, os
Import("env")
root = env.subst("$PROJECT_DIR")
gen = os.path.join(env.subst("$BUILD_DIR"), "generated")
os.makedirs(gen, exist_ok=True)
src = os.path.join(root, "web", "index.html")
data = gzip.compress(open(src, "rb").read(), compresslevel=9, mtime=0)
body = ",".join(str(b) for b in data)
text = ("#pragma once\n#include <Arduino.h>\n"
        "static const uint8_t INDEX_GZ[] PROGMEM = {%s};\n"
        "static const size_t INDEX_GZ_LEN = %d;\n") % (body, len(data))
out = os.path.join(gen, "web_index.h")
if not os.path.exists(out) or open(out).read() != text:
    open(out, "w").write(text)
print("embed_web: index.html %d -> %d bytes gz" % (os.path.getsize(src), len(data)))
env.Append(CPPPATH=[gen])
