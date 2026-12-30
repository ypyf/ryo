"""Check profile defaults, diagnostic metadata, and native linking."""

from pathlib import Path
import subprocess
import sys
import tempfile


ryo = Path(sys.argv[1]).resolve()
with tempfile.TemporaryDirectory(prefix="ryo-build-profiles-") as temporary:
    root = Path(temporary)
    (root / "main.ryo").write_text(
        "func leaf() { panic(); }\nfunc main() { leaf(); }\ntest { leaf(); }\n"
    )
    manifest = root / "ryo.toml"
    help_text = subprocess.run([ryo, "help"], capture_output=True, text=True, check=True).stdout
    assert "--debug" not in help_text and "dev" in help_text
    rejected = subprocess.run([ryo, "build", "--debug"], cwd=root, capture_output=True, text=True)
    assert rejected.returncode != 0 and "unknown option" in rejected.stderr

    def emit(command="compile", args=(), profile=None):
        if profile is None:
            manifest.unlink(missing_ok=True)
        else:
            manifest.write_text('name = "profiles"\n' + profile)
        output = root / "output.ll"
        result = subprocess.run(
            [ryo, command, *args, "--emit=llvm-ir", "-o", output],
            cwd=root, capture_output=True, text=True,
        )
        assert result.returncode == 0, result.stderr
        return output.read_text()

    for config in (None, "[profile.dev]\n[profile.release]\n[profile.test]\n"):
        for command, args, expected in (
            ("compile", (), True),
            ("compile", ("--release",), False),
            ("test", (), True),
        ):
            ir = emit(command, args, config)
            assert ("!DICompileUnit" in ir) == expected
            assert ("source.trace.frame" in ir) == expected

    ir = emit(args=("--release",), profile="[profile.release]\ndebug = true\n")
    assert "!DILocation" in ir and "!DISubprogram" in ir
    assert "source.trace.frame" in ir
    ir = emit(profile="[profile.dev]\ndebug = false\n")
    assert "!DICompileUnit" not in ir and "source.trace.frame" not in ir
    ir = emit(command="test", profile="[profile.test]\ndebug = false\n")
    assert "!DICompileUnit" not in ir and "source.trace.frame" not in ir

    for strip in ('"none"', 'false', '"debuginfo"', '"symbols"', 'true'):
        ir = emit(profile=f"[profile.dev]\ndebug = true\nstrip = {strip}\n")
        keep_debug = strip in ('"none"', 'false')
        assert ("!DICompileUnit" in ir) == keep_debug
        assert ("source.trace.frame" in ir) == keep_debug
        if not keep_debug:
            assert "call void @ryo_rt_trace_enter" not in ir
            assert "call void @ryo_rt_trace_leave" not in ir

    for value in ('debug = "yes"', 'strip = "all"', 'debug = true\ndebug = false'):
        manifest.write_text('name = "profiles"\n[profile.dev]\n' + value + "\n")
        result = subprocess.run([ryo, "build"], cwd=root, capture_output=True, text=True)
        assert result.returncode != 0, value

    for strip, symbols in (('"none"', True), ('"debuginfo"', True), ('"symbols"', False)):
        manifest.write_text(f'name = "profiles"\n[profile.dev]\nstrip = {strip}\n')
        output = root / "output"
        result = subprocess.run(
            [ryo, "build", "-o", output], cwd=root, capture_output=True, text=True
        )
        assert result.returncode == 0, result.stderr
        names = subprocess.run(["nm", output], capture_output=True, text=True)
        assert ("ryo_fn_" in names.stdout) == symbols, names.stdout

    if sys.platform == "linux":
        # Exercise byte literals and source locations with both the primary
        # target machine and parallel workers, even on non-PIE-by-default hosts.
        (root / "main.ryo").write_text(
            'import "std/fmt";\n'
            'func message() []const u8 { return "linked"; }\n'
            'func main() { fmt.print("{}", message()); }\n'
        )
        manifest.write_text(
            'name = "profiles"\n[native.pie]\nlink_args = ["-pie", "-Wl,-z,text"]\n'
        )
        for level, units in ((0, 1), (0, 4), (1, 1), (2, 1), (3, 1)):
            result = subprocess.run(
                [ryo, "run", f"--opt-level={level}", f"--codegen-units={units}", "-o", output],
                cwd=root, capture_output=True, text=True,
            )
            assert result.returncode == 0, result.stderr
            assert result.stdout == "linked", result.stdout
            dynamic = subprocess.run(
                ["readelf", "-d", output], capture_output=True, text=True, check=True
            ).stdout
            assert "libstdc++.so" not in dynamic and "libc++.so" not in dynamic, dynamic
