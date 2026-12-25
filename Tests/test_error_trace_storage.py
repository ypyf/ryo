"""Check nested trace lifetimes and the absence of C heap allocator imports."""

from pathlib import Path
import re
import subprocess
import sys
import tempfile


ryo = Path(sys.argv[1]).resolve()
with tempfile.TemporaryDirectory(prefix="ryo-error-trace-storage-") as temporary:
    root = Path(temporary)
    origins = [f"origin-{index:03}" for index in range(384)]
    origins[5] += "/directory" * 64 + "/source.ryo:12:5"
    (root / "native.c").write_text(
        "#include <stdint.h>\n#include <string.h>\n"
        "extern void ryo_rt_error_trace_start(const void *, uint64_t);\n"
        "extern void ryo_rt_error_trace_write_stderr(void);\n"
        "extern void ryo_rt_error_trace_clear(void);\n"
        "static const char *const origins[] = {\n"
        + ",\n".join(f'    "{origin}"' for origin in origins)
        + "\n};\n"
        "__attribute__((noinline)) void capture_error(const char *origin) {\n"
        "    ryo_rt_error_trace_start(origin, strlen(origin));\n"
        "}\n"
        "void exercise_error_traces(void) {\n"
        "    for (int cycle = 0; cycle < 3; ++cycle) {\n"
        "        for (int index = 0; index < 256; ++index)\n"
        "            capture_error(origins[index]);\n"
        "        for (int index = 255; index >= 128; --index)\n"
        "            ryo_rt_error_trace_write_stderr();\n"
        "        for (int index = 256; index < 384; ++index)\n"
        "            capture_error(origins[index]);\n"
        "        for (int index = 383; index >= 256; --index)\n"
        "            ryo_rt_error_trace_write_stderr();\n"
        "        for (int index = 127; index >= 0; --index)\n"
        "            ryo_rt_error_trace_write_stderr();\n"
        "        ryo_rt_error_trace_clear();\n"
        "        ryo_rt_error_trace_write_stderr();\n"
        "    }\n"
        "}\n"
    )
    (root / "main.ryo").write_text(
        'extern "C" func exercise_error_traces();\n'
        "func main() { exercise_error_traces(); }\n"
    )
    (root / "ryo.toml").write_text(
        'name = "error-trace-storage"\n[native.trace]\nsources = ["native.c"]\n'
        'c_args = ["-O2", "-fno-optimize-sibling-calls"]\n'
        'link_args = ["-rdynamic"]\n'
    )
    artifact = root / "output"
    result = subprocess.run(
        [ryo, "build", "-o", artifact], cwd=root, capture_output=True, text=True
    )
    assert result.returncode == 0, result.stderr
    result = subprocess.run([artifact], capture_output=True, text=True)
    assert result.returncode == 0 and not result.stdout, result
    expected = (
        list(reversed(origins[128:256]))
        + list(reversed(origins[256:384]))
        + list(reversed(origins[:128]))
    ) * 3
    reported = re.findall(r"^  at (origin-.*)$", result.stderr, re.MULTILINE)
    assert reported == expected, reported
    # The native helper has returned before each saved stack is printed.
    assert len(re.findall(r" capture_error \+ [0-9]+\n", result.stderr)) == len(expected)
    imports = subprocess.run(["nm", "-u", artifact], capture_output=True, text=True, check=True)
    assert not re.search(r"\b_?(?:malloc|calloc|realloc|free)$", imports.stdout, re.MULTILINE), imports.stdout
