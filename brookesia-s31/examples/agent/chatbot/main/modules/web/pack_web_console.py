import gzip
import sys
from pathlib import Path


source = Path(sys.argv[1]).read_text(encoding="utf-8")
html = source.split('R"HTML(', 1)[1].rsplit(')HTML"', 1)[0].encode("utf-8")
compressed = gzip.compress(html, compresslevel=9, mtime=0)
rows = (", ".join(f"0x{value:02x}" for value in compressed[i:i + 16])
        for i in range(0, len(compressed), 16))
Path(sys.argv[2]).write_text(
    "#pragma once\n"
    "namespace web {\n"
    f"inline constexpr unsigned kWebConsoleLength = {len(html)};\n"
    "inline constexpr unsigned char kWebConsoleGzip[] = {\n    "
    + ",\n    ".join(rows) + "\n};\n}\n",
    encoding="utf-8",
)
