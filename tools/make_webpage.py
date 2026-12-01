#!/usr/bin/env python3
"""make_webpage.py — turn viewer/web.html into viewer/web_page.h (one C string), so the web
viewer carries its page inside the program. Run from the project folder: make webpage"""
src = open("viewer/web.html").read().split("\n")[:-1]
out = ["/* web_page.h — the page of the web viewer, as one C string. GENERATED from web.html:",
       " * edit web.html, then run:  make webpage  */",
       "#ifndef WEB_PAGE_H", "#define WEB_PAGE_H", "", "static const char WEB_PAGE[] ="]
for line in src:
    out.append('    "' + line.replace("\\", "\\\\").replace('"', '\\"') + '\\n"')
out[-1] += ";"
out += ["", "#endif", ""]
open("viewer/web_page.h", "w").write("\n".join(out))
