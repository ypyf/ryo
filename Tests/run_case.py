#!/usr/bin/env python3
"""Discover and run Ryo tests, with optional source-comment expectations."""

import argparse
import json
import os
import re
import shlex
import subprocess
import sys
import tempfile
from pathlib import Path

DIRECTIVE = re.compile(
    r"^\s*//\s*(RUN|PROJECT|CWD|DIRECTORY|EXIT|TIMEOUT|DIAGNOSTIC-COUNT|(?:STDOUT|STDERR|ARTIFACT)-(?:EXACT|FILE|CONTAINS|ABSENT|REGEX)):\s*(.*)$"
)


def read_directives(source):
    """Read ordered process steps; quoted text uses JSON string escapes."""
    project = None
    steps = []
    for number, line in enumerate(source.read_text(encoding="utf-8").splitlines(), 1):
        match = DIRECTIVE.fullmatch(line)
        if not match:
            continue
        key, value = match.groups()
        context = f"{source}:{number}"
        if key == "RUN":
            words = shlex.split(value)
            if not words:
                raise ValueError(f"{context}: RUN requires a command")
            steps.append({"command": words[0], "args": words[1:]})
        elif key == "PROJECT":
            project = (source.parent / value).resolve()
        else:
            if not steps:
                raise ValueError(f"{context}: {key} requires a preceding RUN")
            step = steps[-1]
            if key in ("CWD", "DIRECTORY"):
                step[key.lower()] = value
            elif key in ("EXIT", "TIMEOUT", "DIAGNOSTIC-COUNT"):
                step[key.lower().replace("-", "_")] = (
                    value if value == "failure" else int(value)
                )
            else:
                stream, kind = key.lower().split("-", 1)
                text = json.loads(value)
                if not isinstance(text, str):
                    raise ValueError(f"{context}: {key} requires a quoted string")
                expectation = step.setdefault(stream, {})
                if kind in ("contains", "absent", "regex"):
                    expectation.setdefault(kind, []).append(text)
                else:
                    if kind in expectation:
                        raise ValueError(f"{context}: duplicate {key}")
                    expectation[kind] = (
                        str((source.parent / text).resolve())
                        if kind == "file"
                        else text
                    )
    return project, steps


def discover(directory):
    """Discover independent test sources below a directory."""
    directory = directory.resolve()
    for source in sorted(directory.rglob("*.ryo")):
        text = source.read_text(encoding="utf-8")
        if not re.search(r"^\s*(?://\s*RUN:|test(?:\s|\{))", text, re.MULTILINE):
            continue
        included = False
        for ancestor in source.parent.parents:
            if ancestor == directory:
                break
            if (ancestor / "ryo.toml").is_file() or len(
                list(ancestor.glob("*.ryo"))
            ) > 1:
                included = True
                break
        if included:
            continue
        case_directory = source.parent
        name = (
            case_directory.relative_to(directory).as_posix()
            if source.name == "main.ryo" or source.stem == source.parent.name
            else source.relative_to(directory).with_suffix("").as_posix()
        )
        yield name, source


def diagnostic_headers(stderr):
    headers = []
    for line in stderr.splitlines():
        location, separator, message = line.partition(": ")
        if separator and location and not location[0].isspace() and "|" not in location:
            if not message.startswith("note:"):
                headers.append(line)
    return headers


def check_text(actual, expected, label):
    for key, value in expected.items():
        if key == "exact":
            assert actual == value, f"{label}: expected {value!r}, received {actual!r}"
        elif key == "file":
            assert actual == Path(value).read_text(encoding="utf-8"), (
                f"{label}: differs from {value}\n{actual}"
            )
        elif key in ("contains", "absent", "regex"):
            for pattern in value:
                found = (
                    re.search(pattern, actual, re.MULTILINE)
                    if key == "regex"
                    else pattern in actual
                )
                assert bool(found) == (key != "absent"), (
                    f"{label}: {key} {pattern!r}\n{actual}"
                )
        else:
            raise ValueError(f"unknown text expectation: {key}")


def run_case(source, ryo):
    if source.is_dir():
        raise ValueError(f"{source}: CTest runner expects one test source file")
    project_source, steps = read_directives(source)
    if not steps and re.search(
        r"^\s*test(?:\s|\{)", source.read_text(encoding="utf-8"), re.MULTILINE
    ):
        # Assertions in ordinary suites run at both optimization levels.
        # External process expectations define their complete command sequence.
        steps = [
            {"command": "test", "args": [f"--opt-level={level}"]}
            for level in (0, 3)
        ]
    if not steps:
        raise ValueError(f"{source}: no test blocks or RUN directives")
    project = project_source or source.parent
    with tempfile.TemporaryDirectory(prefix=".ryo-test-", dir=project) as temporary:
        root = Path(temporary)
        artifact = root / "output"
        for number, step in enumerate(steps, 1):
            command = step["command"]
            cwd = (project / step.get("cwd", ".")).resolve()
            assert cwd.is_relative_to(project.resolve()), (
                f"CWD escapes project: {step.get('cwd', '.')}"
            )
            args = step.get("args", [])
            if command == "execute":
                argv = [str(artifact), *args]
            else:
                argv = [str(ryo), command]
                if "directory" in step:
                    argv.append(step["directory"])
                if command in ("compile", "build", "run", "test"):
                    argv += ["-o", str(artifact)]
                    argv += ["--target-dir", str(root / "target")]
                argv += args
                artifact.unlink(missing_ok=True)
            result = subprocess.run(
                argv,
                cwd=cwd,
                capture_output=True,
                encoding="utf-8",
                timeout=step.get("timeout", 60),
                env={**os.environ, "NO_COLOR": "1"},
            )
            context = f"step {number}: {argv}\nexit: {result.returncode}\nstdout:\n{result.stdout}\nstderr:\n{result.stderr}"
            wanted = step.get("exit", 0)
            if wanted == "failure":
                assert command in ("execute", "test"), (
                    "runtime failures require execute or test"
                )
                assert result.returncode != 0, context
                if command == "test":
                    assert artifact.is_file(), (
                        context
                        + "\nmissing test artifact; the command may have failed during compilation"
                    )
            else:
                assert result.returncode == wanted, context
            for stream in ("stdout", "stderr"):
                if stream in step:
                    check_text(
                        getattr(result, stream), step[stream], context + "\n" + stream
                    )
            if "diagnostic_count" in step:
                headers = diagnostic_headers(result.stderr)
                assert len(headers) == step["diagnostic_count"], (
                    context + f"\nprimary diagnostics: {headers}"
                )
            if wanted == 0 and command in ("compile", "build", "test"):
                assert artifact.is_file(), context + "\nmissing output artifact"
            if "artifact" in step:
                check_text(
                    artifact.read_text(encoding="utf-8"), step["artifact"], context + "\nartifact"
                )


def main():
    if not __debug__:
        raise RuntimeError("Run the test framework with Python assertions enabled")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ryo", type=Path)
    parser.add_argument(
        "--list",
        type=Path,
        metavar="TEST_ROOT",
        help="list tests below TEST_ROOT for CTest registration",
    )
    parser.add_argument("source", type=Path, nargs="?")
    options = parser.parse_args()
    if options.list is not None:
        for name, source in discover(options.list):
            print(f"{name}|{source}")
        return 0
    if options.ryo is None or options.source is None:
        parser.error("--ryo and one test source file are required")
    try:
        run_case(options.source.resolve(), options.ryo.resolve())
    except (AssertionError, ValueError, OSError, subprocess.TimeoutExpired) as error:
        print(f"FAIL {options.source}: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
