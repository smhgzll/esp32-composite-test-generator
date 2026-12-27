# PlatformIO pre-build step: web/index.html -> src/web_page.h (gzip, in flash)
import gzip
import os

Import("env")  # noqa: F821

root = env["PROJECT_DIR"]  # noqa: F821
src = os.path.join(root, "..", "web", "index.html")
dst = os.path.join(root, "src", "web_page.h")
with open(src, "rb") as f:
    data = gzip.compress(f.read(), 9, mtime=0)
text = ("// Generated from web/index.html by embed_page.py - do not edit.\n#pragma once\n#include <stdint.h>\n"
        "static const uint8_t kIndexGz[] = {" + ",".join(map(str, data)) + "};\n")
if not os.path.exists(dst) or open(dst).read() != text:
    with open(dst, "w") as f:
        f.write(text)
    print("web_page.h: %d bytes gzip" % len(data))
