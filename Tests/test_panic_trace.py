"""Check source/native stack interleaving with optimized C frame pointers omitted."""

from pathlib import Path
import re
import subprocess
import sys
import tempfile


ryo = Path(sys.argv[1]).resolve()
with tempfile.TemporaryDirectory(prefix="ryo-panic-trace-") as temporary:
    root = Path(temporary)
    (root / "native.c").write_text(
        "extern void ryo_rt_abort(void);\n"
        "void native_panic(void) { ryo_rt_abort(); }\n"
        "void native_invoke(void (*callback)(void)) { callback(); }\n"
    )
    (root / "ryo.toml").write_text(
        'name = "panic-trace"\n[native.trace]\nsources = ["native.c"]\n'
        'c_args = ["-O2", "-fomit-frame-pointer", "-funwind-tables", '
        '"-fno-optimize-sibling-calls"]\nlink_args = ["-rdynamic"]\n'
    )
    cases = (
        (
            "func leaf() { panic(); }\nfunc main() { leaf(); }\n",
            r"Panic: execution aborted\n  at main\.ryo:1:15\n\nStack trace:\n"
            r"  at 0x[0-9a-f]{16} ryo_rt_abort_at \+ [0-9]+\n"
            r"  at main\.ryo:1:15\n  at main\.ryo:2:15\n",
        ),
        (
            'extern "C" func native_panic() noreturn;\n'
            "func main() { native_panic(); }\n",
            r"Panic: execution aborted\nStack trace:\n"
            r"  at 0x[0-9a-f]{16} ryo_rt_abort \+ [0-9]+\n"
            r"  at 0x[0-9a-f]{16} native_panic \+ [0-9]+\n"
            r"  at main\.ryo:2:15\n",
        ),
        (
            'type Callback = extern "C" func();\n'
            'extern "C" func native_invoke(f: Callback);\n'
            'pub export "C" func ryo_callback() { panic(); }\n'
            "func main() { native_invoke(ryo_callback); }\n",
            r"Panic: execution aborted\n  at main\.ryo:3:38\n\nStack trace:\n"
            r"  at 0x[0-9a-f]{16} ryo_rt_abort_at \+ [0-9]+\n"
            r"  at main\.ryo:3:38\n"
            r"  at 0x[0-9a-f]{16} native_invoke \+ [0-9]+\n  at main\.ryo:4:15\n",
        ),
    )
    for level in (0, 3):
        for source, expected in cases:
            (root / "main.ryo").write_text(source)
            artifact = root / "output"
            result = subprocess.run(
                [ryo, "build", f"--opt-level={level}", "-o", artifact],
                cwd=root, capture_output=True, text=True,
            )
            assert result.returncode == 0, result.stderr
            result = subprocess.run([artifact], capture_output=True, text=True)
            assert result.returncode != 0, result
            # Native startup frames after the Ryo entry point vary by platform.
            native_tail = r"(?:  at 0x[0-9a-f]{16}(?: [^\n]+ \+ [0-9]+)?\n)*"
            assert re.fullmatch(expected + native_tail, result.stderr), result.stderr
