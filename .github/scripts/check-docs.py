#!/usr/bin/env python3
"""Validate the structure and local links of public Markdown documents."""

from __future__ import annotations

import argparse
import re
import subprocess
import sys
import tempfile
import unicodedata
from pathlib import Path
from urllib.parse import unquote, urlsplit


FENCE_RE = re.compile(r"^ {0,3}(`{3,}|~{3,})")
ATX_RE = re.compile(r"^ {0,3}(#{1,6})(.*)$")
INLINE_LINK_RE = re.compile(r"!?\[[^\]]*\]\((<[^>]+>|[^\s)]+)(?:\s+[^)]*)?\)")
REFERENCE_LINK_RE = re.compile(r"^ {0,3}\[[^\]]+\]:\s*(<[^>]+>|\S+)")
READER_RE = re.compile(r"^> \*\*読者\*\*:")
PAIR_MARKER_RE = re.compile(r"^<!-- pair: ([a-z0-9-]+) -->$")
ROOT_README_PAIR = ("README.md", "README.ja.md")


def tracked_files(root: Path) -> list[str]:
    result = subprocess.run(
        ["git", "ls-files", "--cached", "--others", "--exclude-standard"],
        cwd=root,
        check=True,
        capture_output=True,
        text=True,
    )
    return [name for name in result.stdout.splitlines() if (root / name).is_file()]


def tracked_markdown(root: Path) -> list[Path]:
    return [root / name for name in tracked_files(root) if name.endswith(".md")]


def parse_library_json_excludes(path: Path) -> list[str]:
    import json

    data = json.loads(path.read_text(encoding="utf-8"))
    return list(data.get("export", {}).get("exclude", []))


def parse_idf_component_excludes(path: Path) -> list[str]:
    """Extract files.exclude from idf_component.yml without a YAML dependency.

    Only the exact two-level `files:` / `exclude:` list shape this repo uses is
    supported; anything else must fail loudly, because an exclude list that
    silently parses to empty would turn the package-link gate into a no-op
    while every link still "passes".
    """
    lines = path.read_text(encoding="utf-8").splitlines()
    excludes: list[str] = []
    in_files = False
    in_exclude = False
    for line in lines:
        bare = line.split("#", 1)[0].rstrip()
        if not bare.strip():
            continue
        if not line[0].isspace():
            in_files = bare.strip() == "files:"
            in_exclude = False
            continue
        if in_files and bare.strip() == "exclude:":
            in_exclude = True
            continue
        if in_files and in_exclude:
            item = bare.strip()
            if item.startswith("- "):
                excludes.append(item[2:].strip().strip("\"'"))
            else:
                in_exclude = False
    if not excludes:
        raise ValueError(f"{path.name}: could not parse files.exclude (gate must not run with an empty set)")
    return excludes


def excluded_by(relative: str, patterns: list[str]) -> bool:
    import fnmatch

    for pattern in patterns:
        base = pattern[:-3] if pattern.endswith("/**") else pattern
        if relative == base or relative.startswith(base.rstrip("/") + "/"):
            return True
        if fnmatch.fnmatch(relative, pattern):
            return True
    return False


def package_manifests(root: Path) -> dict[str, list[str]]:
    """Manifest name -> exclude patterns, for the manifests present at root."""
    manifests: dict[str, list[str]] = {}
    library_json = root / "library.json"
    if library_json.is_file():
        manifests["library.json"] = parse_library_json_excludes(library_json)
    idf_yml = root / "idf_component.yml"
    if idf_yml.is_file():
        # The manifest never ships itself; neither do the sibling manifests.
        manifests["idf_component.yml"] = parse_idf_component_excludes(idf_yml)
    return manifests


def visible_lines(text: str) -> list[tuple[int, str]]:
    visible: list[tuple[int, str]] = []
    fence_char = ""
    fence_length = 0
    for number, line in enumerate(text.splitlines(), 1):
        match = FENCE_RE.match(line)
        if match:
            marker = match.group(1)
            if not fence_char:
                fence_char, fence_length = marker[0], len(marker)
                continue
            if marker[0] == fence_char and len(marker) >= fence_length and not line[match.end() :].strip():
                fence_char, fence_length = "", 0
                continue
        if not fence_char:
            visible.append((number, line))
    return visible


def heading_text(line: str) -> tuple[int, str] | None:
    match = ATX_RE.match(line)
    if not match or (match.group(2) and not match.group(2)[0].isspace()):
        return None
    text = re.sub(r"\s+#+\s*$", "", match.group(2).strip())
    return len(match.group(1)), text


def github_slug(text: str) -> str:
    text = re.sub(r"<[^>]*>", "", text)
    text = re.sub(r"!?\[([^\]]+)\]\([^)]*\)", r"\1", text)
    text = text.replace("`", "").replace("*", "").replace("~", "")
    text = re.sub(r"\s", "-", text.casefold())
    chars = []
    for char in text:
        category = unicodedata.category(char)
        if char in "-_" or not category.startswith(("P", "S", "C")):
            chars.append(char)
    return "".join(chars)


def anchors_for(text: str) -> set[str]:
    anchors: set[str] = set()
    for _, line in visible_lines(text):
        heading = heading_text(line)
        if not heading:
            continue
        base = github_slug(heading[1])
        candidate = base
        suffix = 0
        while candidate in anchors:
            suffix += 1
            candidate = f"{base}-{suffix}"
        anchors.add(candidate)
    return anchors


def link_targets(line: str) -> list[str]:
    line = re.sub(r"(`+).*?\1", "", line)
    targets = [match.group(1) for match in INLINE_LINK_RE.finditer(line)]
    reference = REFERENCE_LINK_RE.match(line)
    if reference:
        targets.append(reference.group(1))
    return [target[1:-1] if target.startswith("<") and target.endswith(">") else target for target in targets]


def paired_h2_sections(text: str) -> tuple[list[str], list[str]]:
    """Return ordered pair markers and marker/H2 adjacency errors."""
    lines = visible_lines(text)
    markers: list[str] = []
    errors: list[str] = []
    for index, (number, line) in enumerate(lines):
        marker = PAIR_MARKER_RE.fullmatch(line)
        heading = heading_text(line)
        if marker:
            markers.append(marker.group(1))
            if index + 1 >= len(lines):
                errors.append(f"line {number}: pair marker must immediately precede an H2")
                continue
            next_number, next_line = lines[index + 1]
            next_heading = heading_text(next_line)
            if next_number != number + 1 or not next_heading or next_heading[0] != 2:
                errors.append(f"line {number}: pair marker must immediately precede an H2")
        if heading and heading[0] == 2:
            if index == 0:
                errors.append(f"line {number}: every H2 must immediately follow a pair marker")
                continue
            previous_number, previous_line = lines[index - 1]
            if previous_number != number - 1 or not PAIR_MARKER_RE.fullmatch(previous_line):
                errors.append(f"line {number}: every H2 must immediately follow a pair marker")
    return markers, errors


def validate(root: Path, files: list[Path] | None = None) -> list[str]:
    root = root.resolve()
    full_scan = files is None
    files = tracked_markdown(root) if full_scan else files
    errors: list[str] = []
    text_cache: dict[Path, str] = {}
    anchor_cache: dict[Path, set[str]] = {}
    # Package-link gate: a Markdown file that ships in a published package must
    # not carry relative links into paths that package excludes (they resolve
    # in a repository checkout but are dead in the delivered archive). Checked
    # against the exclude lists parsed from the manifests themselves so the
    # gate follows manifest edits instead of a hand-copied list.
    manifests = package_manifests(root) if full_scan else {}
    all_tracked = tracked_files(root) if manifests else []

    for path in files:
        path = path.resolve()
        relative = path.relative_to(root)
        text = path.read_text(encoding="utf-8")
        text_cache[path.resolve()] = text
        visible = visible_lines(text)
        h1_count = 0
        for number, line in visible:
            match = ATX_RE.match(line)
            if match and match.group(2) and not match.group(2)[0].isspace():
                errors.append(f"{relative}:{number}: ATX heading marker must be followed by a space")
                continue
            heading = heading_text(line)
            if heading and heading[0] == 1:
                h1_count += 1
        if h1_count != 1:
            errors.append(f"{relative}: expected exactly one H1 heading, found {h1_count}")

        if relative.parts and relative.parts[0] == "spec":
            first_eight = text.splitlines()[:8]
            if not any(READER_RE.match(line) for line in first_eight):
                errors.append(f"{relative}: primary reader label is missing from the first 8 lines")

        for number, line in visible:
            for raw_target in link_targets(line):
                parsed = urlsplit(raw_target)
                if parsed.scheme or raw_target.startswith(("//", "/")):
                    continue
                target_path = path if not parsed.path else path.parent / unquote(parsed.path)
                target_path = target_path.resolve()
                try:
                    target_path.relative_to(root)
                except ValueError:
                    errors.append(f"{relative}:{number}: relative link escapes the repository: {raw_target}")
                    continue
                if not target_path.exists():
                    errors.append(f"{relative}:{number}: link target does not exist: {raw_target}")
                    continue
                target_rel = target_path.relative_to(root).as_posix()
                for manifest, patterns in manifests.items():
                    if excluded_by(relative.as_posix(), patterns):
                        continue  # this document does not ship in that package
                    if manifest == "idf_component.yml" and (
                        target_rel == "examples" or target_rel.startswith("examples/")
                    ):
                        # examples/ is left out of the IDF component because a
                        # component build never consumes them; the links stay
                        # valid in the repository and the PlatformIO package,
                        # so they are exempt rather than rewritten to URLs.
                        continue
                    if target_path.is_dir():
                        prefix = target_rel.rstrip("/") + "/" if target_rel else ""
                        shipped = any(
                            name.startswith(prefix) and not excluded_by(name, patterns) for name in all_tracked
                        )
                    else:
                        shipped = not excluded_by(target_rel, patterns)
                    if not shipped:
                        errors.append(
                            f"{relative}:{number}: link target is excluded from the {manifest} package: {raw_target}"
                        )
                if not parsed.fragment:
                    continue
                if target_path.is_dir():
                    target_path = target_path / "README.md"
                if target_path.suffix.lower() != ".md" or not target_path.is_file():
                    errors.append(f"{relative}:{number}: anchor target is not a Markdown file: {raw_target}")
                    continue
                target_text = text_cache.get(target_path)
                if target_text is None:
                    target_text = target_path.read_text(encoding="utf-8")
                    text_cache[target_path] = target_text
                anchors = anchor_cache.setdefault(target_path, anchors_for(target_text))
                anchor = unquote(parsed.fragment).casefold()
                if anchor not in anchors:
                    errors.append(f"{relative}:{number}: anchor does not exist: {raw_target}")
    if full_scan:
        pair_paths = [root / name for name in ROOT_README_PAIR]
        if not all(path.is_file() for path in pair_paths):
            errors.append("README.md and README.ja.md must both exist")
        else:
            parsed = [paired_h2_sections(path.read_text(encoding="utf-8")) for path in pair_paths]
            marker_lists = [item[0] for item in parsed]
            for name, markers, section_errors in zip(ROOT_README_PAIR, marker_lists, (item[1] for item in parsed)):
                errors.extend(f"{name}: {error}" for error in section_errors)
                if not markers:
                    errors.append(f"{name}: paired README section markers are missing")
                if len(markers) != len(set(markers)):
                    errors.append(f"{name}: paired README section markers must be unique")
            if marker_lists[0] != marker_lists[1]:
                errors.append(
                    "README.md and README.ja.md must use the same ordered <!-- pair: ... --> section markers"
                )
    return errors


def self_test() -> int:
    with tempfile.TemporaryDirectory() as temporary:
        base = Path(temporary)
        root = base / "repo"
        root.mkdir()
        subprocess.run(["git", "init", "-q"], cwd=root, check=True)
        readme = root / "README.md"
        readme_ja = root / "README.ja.md"
        readme.write_text("# Readme\n\n<!-- pair: overview -->\n## Overview\n", encoding="utf-8")
        readme_ja.write_text("# Readme\n\n<!-- pair: overview -->\n## 概要\n", encoding="utf-8")
        (root / "spec").mkdir()
        good = root / "spec" / "good.md"
        good.write_text(
            "# 文書\n\n> **読者**: 利用者向け。\n\n## Unicode 見出し\n## Unicode 見出し\n"
            "```sh\n#not-a-heading\n[ignored](missing.md)\n```oops\n#still-not-a-heading\n```\n"
            "[first](#unicode-見出し) [second](#unicode-見出し-1)\n",
            encoding="utf-8",
        )
        subprocess.run(["git", "add", "README.md", "README.ja.md", "spec/good.md"], cwd=root, check=True)
        assert not validate(root), validate(root)
        assert github_slug("v0 + v2") == "v0--v2"
        collision_text = "# Foo\n## Foo\n## Foo-1\n"
        assert anchors_for(collision_text) == {"foo", "foo-1", "foo-1-1"}

        deleted = root / "deleted.md"
        deleted.write_text("# Deleted\n", encoding="utf-8")
        referring = root / "referring.md"
        referring.write_text("# Referring\n\n[deleted](deleted.md)\n", encoding="utf-8")
        subprocess.run(["git", "add", "deleted.md", "referring.md"], cwd=root, check=True)
        deleted.unlink()
        errors = validate(root)
        assert any("link target does not exist: deleted.md" in error for error in errors), errors
        assert not any(error.startswith("deleted.md:") for error in errors), errors

        bad = root / "bad.md"
        bad.write_text("#bad\n\n[missing](none.md) [anchor](spec/good.md#missing)\n", encoding="utf-8")
        errors = validate(root, [bad])
        assert any("followed by a space" in error for error in errors), errors
        assert any("exactly one H1" in error for error in errors), errors
        assert any("does not exist" in error for error in errors), errors
        assert any("anchor does not exist" in error for error in errors), errors

        no_reader = root / "spec" / "no-reader.md"
        no_reader.write_text("# No reader\n", encoding="utf-8")
        errors = validate(root, [no_reader])
        assert any("reader label is missing" in error for error in errors), errors

        (base / "outside.md").write_bytes(b"\xff")
        outside_link = root / "outside-link.md"
        outside_link.write_text("# Outside link\n\n[outside](../outside.md#anything)\n", encoding="utf-8")
        errors = validate(root, [outside_link])
        assert any("escapes the repository" in error for error in errors), errors

        bad.unlink()
        no_reader.unlink()
        outside_link.unlink()
        deleted.write_text("# Deleted\n", encoding="utf-8")
        assert not validate(root), validate(root)
        readme_ja.write_text(
            "# Readme\n\n<!-- pair: overview -->\n## 概要\n\n```md\n<!-- pair: ignored -->\n## Ignored\n```\n",
            encoding="utf-8",
        )
        assert not validate(root), validate(root)
        # Package-link gate: a shipped md linking into a manifest-excluded path
        # must fail for that manifest; examples/ is exempt for the IDF
        # component only; an unparsable files.exclude must raise, not no-op.
        (root / "test").mkdir()
        (root / "test" / "notes.md").write_text("# Notes\n", encoding="utf-8")
        (root / "examples").mkdir()
        (root / "examples" / "demo.md").write_text("# Demo\n", encoding="utf-8")
        (root / "library.json").write_text('{"export": {"exclude": ["test"]}}\n', encoding="utf-8")
        (root / "idf_component.yml").write_text(
            'files:\n  exclude:\n    - "test/**"\n    - "examples/**"\n', encoding="utf-8"
        )
        packaged = root / "spec" / "packaged.md"
        packaged.write_text(
            "# Packaged\n\n> **読者**: 利用者向け。\n\n"
            "[t](../test/notes.md) [d](../test/) [e](../examples/demo.md)\n",
            encoding="utf-8",
        )
        subprocess.run(["git", "add", "-A"], cwd=root, check=True)
        errors = validate(root)
        assert any("excluded from the library.json package: ../test/notes.md" in e for e in errors), errors
        assert any("excluded from the idf_component.yml package: ../test/notes.md" in e for e in errors), errors
        assert any("../test/" in e and "library.json" in e for e in errors), errors
        assert not any("demo.md" in e for e in errors), errors
        (root / "idf_component.yml").write_text("files:\n  include:\n    - src\n", encoding="utf-8")
        try:
            validate(root)
            raise AssertionError("unparsable files.exclude must raise")
        except ValueError:
            pass
        for cleanup in (packaged, root / "library.json", root / "idf_component.yml",
                        root / "test" / "notes.md", root / "examples" / "demo.md"):
            cleanup.unlink()
        (root / "test").rmdir()
        (root / "examples").rmdir()
        assert not validate(root), validate(root)

        readme_ja.write_text("# Readme\n\n<!-- pair: start -->\n## 概要\n", encoding="utf-8")
        errors = validate(root)
        assert any("same ordered" in error for error in errors), errors
        readme_ja.write_text("# Readme\n\n<!-- pair: overview -->\n## 概要\n\n## 追加\n", encoding="utf-8")
        errors = validate(root)
        assert any("every H2" in error for error in errors), errors
        readme.unlink()
        readme_ja.unlink()
        errors = validate(root)
        assert any("must both exist" in error for error in errors), errors
    print("OK: check-docs self-test")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    # Parser regressions must fail the real check, not only the opt-in flag.
    rc = self_test()
    if rc:
        return rc
    root = Path(__file__).resolve().parents[2]
    errors = validate(root)
    if errors:
        print("\n".join(errors))
        print(f"FAILED: Markdown document checks ({len(errors)} errors)")
        return 1
    print("OK: Markdown document checks")
    return 0


if __name__ == "__main__":
    sys.exit(main())
