#!/usr/bin/env python3
"""Static dev-loop hygiene gate for Hydraulics (<100 ms, stdlib only).

Rules:
  1. no-full-lto-in-dev
  2. no-ephemeral-blood-db
  3. no-file-level-blood-test
  4. no-vm-engine-on-sim-pkgs
  5. tag-uncacheable-tests
  6. no-lint-allowlist-regressions
  7. no-monolithic-mirror-regression (500L fn cap on mirror*.blood + workspace 750L file-size ratchet via scripts/file-size-owed.json)
  8. agents-docs-sync
"""

from __future__ import annotations

import argparse
from bisect import bisect_right
from dataclasses import dataclass
import json
import os
import pathlib
import re
import sys
import tempfile
import time

DEV_MAKE_TARGETS = frozenset(
    {
        "fast",
        "smoke",
        "check",
        "typecheck",
        "lint",
        "test",
        "build-dev",
        "build",
        "hygiene",
        "test-scripts",
        "watch",
        "dev",
    }
)

SHELL_CONTROL_KEYWORDS = frozenset(
    {
        "if",
        "elif",
        "then",
        "else",
        "while",
        "until",
        "do",
        "!",
    }
)

WRAPPER_COMMANDS = frozenset(
    {
        "env",
        "exec",
        "time",
        "command",
        "nohup",
        "timeout",
        "gtimeout",
        "nice",
        "sudo",
        "heavy",
        "run_cmd",
    }
)

GLOBAL_BLOOD_VALUE_FLAGS = frozenset(
    {
        "--db",
        "--slot",
        "--config",
        "--target",
        "--opt",
        "--lto",
        "--color",
        "--format",
        "--jobs",
        "--threads",
        "--cache-dir",
        "-C",
        "--manifest-path",
    }
)

TEST_VALUE_FLAGS = frozenset(
    {
        "-k",
        "--filter",
        "--tag",
        "--skip-tag",
        "--timeout",
        "--engine",
        "--seed",
        "--jobs",
        "--threads",
        "--db",
        "--slot",
        "--format",
        "--slowest",
        "--target",
        "--color",
    }
)

REQUIRED_AGENTS_TOKENS = (
    "make fast",
    "make smoke",
    "make check",
    "make pre-push",
    "make hygiene",
    "scripts/check-dev-hygiene.py",
)

STDLIB_EXTERN_SERVICES = ("std.os.Libc",)

ASSIGN_RE = re.compile(r"^([A-Za-z_][A-Za-z0-9_]*)=(.*)$", re.DOTALL)
VAR_REF_RE = re.compile(r"\$[({]?([A-Za-z_][A-Za-z0-9_]*)[)}]?")
DEFINE_START_RE = re.compile(r"^\s*(?:override\s+|export\s+)?define\s+([A-Za-z_][A-Za-z0-9_.-]*)\b")
DEFINE_END_RE = re.compile(r"^\s*endef\b")
MAKE_CALL_REF_RE = re.compile(r"\$[({]\s*(?:call\s+)?([A-Za-z_][A-Za-z0-9_.-]*)(?:[\s,)}])")
MAKE_CALL_ARGS_RE = re.compile(r"\$(?:\(\s*call\s+([A-Za-z_][A-Za-z0-9_.-]*)(?:\s*,\s*([^)]*))?\s*\)|\{\s*call\s+([A-Za-z_][A-Za-z0-9_.-]*)(?:\s*,\s*([^}]*))?\s*\})")
MAKE_PARAM_REF_RE = re.compile(r"\$(?:\(([0-9]+)\)|\{([0-9]+)\})")
MAKE_ASSIGN_OP_RE = re.compile(r"^\s*([A-Za-z_][A-Za-z0-9_]*)\s*(?::=|::=|\?=|\+=|=)\s*(.*)$")
MAKE_GLOBAL_PREFIX_RE = re.compile(r"^(?:(?:export|override)\s+)+")
TOP_FN_RE = re.compile(r"^(?:pub|priv)?\s*fn\s+([A-Za-z0-9_.]+)")
FN_DECL_RE = re.compile(r"\bfn[ \t]+([A-Za-z0-9_.]+)[ \t]*(?:<[^>\n]*>)?[ \t]*\(")
FN_LINE_PREFIX_RE = re.compile(r"^[ \t]*(?:(?:@[A-Za-z_][A-Za-z0-9_]*(?:\([^)\n]*\))?|\)|[^()]*\))[ \t]+)*(?:(?:pub|priv)[ \t]+)?$")
EXTERN_SVC_RE = re.compile(r"\bextern\s+service\s+([A-Za-z_][A-Za-z0-9_]*)\b")
SEED_PARAM_RE = re.compile(r"\(\s*seed\s*:\s*u64\s*\)")
YAML_KEY_RE = re.compile(r"^(\s*)(?:-\s+)?([A-Za-z0-9_-]+)\s*:(.*)$")
YAML_ENV_ITEM_RE = re.compile(r"^(\s*)([A-Za-z_][A-Za-z0-9_]*)\s*:(.*)$")
YAML_BLOCK_HEADER_RE = re.compile(r"^([|>])([1-9])?([+-])?(?:\s+#.*)?$")
QUOTED_HEREDOC_RE = re.compile(r"<<(-?)\s*(?:'([^']+)'|\"([^\"]+)\"|\\([A-Za-z0-9_.-]+))")
SH_FUNC_START_RE = re.compile(r"^\s*(?:function\s+)?([A-Za-z_][A-Za-z0-9_]*)\s*(?:\(\s*\))?\s*\{")
TEST_DECL_RE = re.compile(r'(?:^|[ \t)])test[ \t]+"', re.M)
ATTR_NAME_RE = re.compile(r"@(?:tag|skip|timeout|target)$")
TAG_ARG_RE = re.compile(r'//[^\n]*|/\*[\s\S]*?\*/|"(?P<tag>(?:[^"\\]|\\.)*)"')


@dataclass(frozen=True)
class Finding:
    rule: str
    path: str
    line: int
    message: str


def _rel(root: pathlib.Path, path: pathlib.Path) -> str:
    try:
        return path.relative_to(root).as_posix()
    except ValueError:
        return path.as_posix()


def _ends_with_odd_backslash(line: str) -> bool:
    count = 0
    idx = len(line) - 1
    while idx >= 0 and line[idx] == "\\":
        count += 1
        idx -= 1
    return (count % 2) == 1


def _join_continuations(lines: list[str], start_idx: int) -> tuple[str, int]:
    """Join trailing-backslash continuations starting at start_idx."""
    parts = [lines[start_idx]]
    idx = start_idx
    while _ends_with_odd_backslash(parts[-1]) and idx + 1 < len(lines):
        parts[-1] = parts[-1][:-1]
        idx += 1
        parts.append(lines[idx])
    return " ".join(p.lstrip("\t") if n > 0 else p for n, p in enumerate(parts)), idx + 1


def _find_make_rule_colon(line: str) -> int:
    depth = 0
    i = 0
    while i < len(line):
        ch = line[i]
        if ch == "$" and i + 1 < len(line) and line[i + 1] in "({":
            depth += 1
            i += 2
            continue
        if ch in ")}":
            if depth > 0:
                depth -= 1
            i += 1
            continue
        if depth == 0 and ch == ":":
            if i + 1 < len(line) and line[i + 1] in ("=", ":"):
                return -1
            return i
        i += 1
    return -1


@dataclass
class ParsedMakefile:
    recipes: list[tuple[str, int, str]]
    defines: dict[str, list[tuple[int, str]]]
    target_vars: list[tuple[str, int, str, str]]
    global_vars: list[tuple[int, str, str]]


def parse_makefile(text: str) -> ParsedMakefile:
    """Parse Makefile recipes, define...endef macros, target-specific vars, and global vars."""
    lines = text.splitlines()
    recipes: list[tuple[str, int, str]] = []
    defines: dict[str, list[tuple[int, str]]] = {}
    target_vars: list[tuple[str, int, str, str]] = []
    global_vars: list[tuple[int, str, str]] = []
    in_define: str | None = None
    define_buf: list[tuple[int, str]] = []
    current_targets: list[str] = []
    idx = 0
    while idx < len(lines):
        raw = lines[idx]
        if in_define is not None:
            if DEFINE_END_RE.match(raw):
                defines[in_define] = define_buf
                in_define = None
                define_buf = []
            else:
                define_buf.append((idx + 1, raw))
            idx += 1
            continue
        m_def = DEFINE_START_RE.match(raw)
        if m_def:
            in_define = m_def.group(1)
            define_buf = []
            current_targets = []
            idx += 1
            continue
        if raw.startswith("\t"):
            start_line = idx + 1
            joined, next_idx = _join_continuations(lines, idx)
            recipe = joined.lstrip("\t ")
            while recipe and recipe[0] in "@-+":
                recipe = recipe[1:].lstrip(" \t")
            if current_targets and recipe:
                for tgt in current_targets:
                    recipes.append((tgt, start_line, recipe))
            idx = next_idx
            continue
        stripped = raw.strip()
        if not stripped or stripped.startswith("#"):
            idx += 1
            continue
        start_line = idx + 1
        joined, next_idx = _join_continuations(lines, idx)
        idx = next_idx
        jstrip = joined.strip()
        assign_cand = MAKE_GLOBAL_PREFIX_RE.sub("", jstrip)
        if _find_make_rule_colon(assign_cand) < 0:
            m_gvar = MAKE_ASSIGN_OP_RE.match(assign_cand)
            if m_gvar:
                gval = _strip_shell_comment(m_gvar.group(2)).strip()
                global_vars.append((start_line, m_gvar.group(1), gval))
                current_targets = []
                continue
        first_word = jstrip.split(None, 1)[0]
        if first_word in {
            "ifeq",
            "ifneq",
            "ifdef",
            "ifndef",
            "else",
            "endif",
            "include",
            "-include",
            "sinclude",
            "export",
            "unexport",
            "override",
            "vpath",
        }:
            current_targets = []
            continue
        colon = _find_make_rule_colon(joined)
        if colon < 0:
            current_targets = []
            continue
        lhs = joined[:colon].strip()
        rhs = joined[colon + 1 :]
        if lhs.startswith("."):
            current_targets = []
            continue
        targets = [t for t in lhs.split() if t]
        if ";" in rhs:
            rhs_before, inline_recipe = rhs.split(";", 1)
            inline_recipe = inline_recipe.strip()
            while inline_recipe and inline_recipe[0] in "@-+":
                inline_recipe = inline_recipe[1:].lstrip(" \t")
            m_tvar = MAKE_ASSIGN_OP_RE.match(rhs_before)
            if m_tvar and not inline_recipe:
                tval = _strip_shell_comment(m_tvar.group(2)).strip()
                for tgt in targets:
                    target_vars.append((tgt, start_line, m_tvar.group(1), tval))
                current_targets = []
                continue
            current_targets = targets
            if inline_recipe:
                for tgt in targets:
                    recipes.append((tgt, start_line, inline_recipe))
            continue
        m_tvar = MAKE_ASSIGN_OP_RE.match(rhs)
        if m_tvar:
            tval = _strip_shell_comment(m_tvar.group(2)).strip()
            for tgt in targets:
                target_vars.append((tgt, start_line, m_tvar.group(1), tval))
            current_targets = []
            continue
        current_targets = targets
    return ParsedMakefile(recipes=recipes, defines=defines, target_vars=target_vars, global_vars=global_vars)


def _extract_quoted_heredoc(line: str) -> tuple[str, bool] | None:
    """Return (delimiter, strip_tabs) if line opens a quoted heredoc outside comments."""
    code = _strip_shell_comment(line)
    m = QUOTED_HEREDOC_RE.search(code)
    if not m:
        return None
    strip_tabs = m.group(1) == "-"
    delim = m.group(2) or m.group(3) or m.group(4)
    return (delim, strip_tabs) if delim else None


def _strip_shell_comment(line: str) -> str:
    quote: str | None = None
    i = 0
    n = len(line)
    while i < n:
        ch = line[i]
        if quote == "'":
            if ch == "'":
                quote = None
        elif quote == '"':
            if ch == "\\" and i + 1 < n:
                i += 2
                continue
            if ch == '"':
                quote = None
        else:
            if ch == "\\" and i + 1 < n:
                i += 2
                continue
            if ch in "'\"":
                quote = ch
            elif ch == "#" and (i == 0 or line[i - 1] in " \t;&|()"):
                return line[:i]
        i += 1
    return line


def parse_shell_lines(text: str) -> list[tuple[int, str]]:
    """Join backslash continuations in shell scripts, skipping quoted heredoc bodies."""
    lines = text.splitlines()
    out: list[tuple[int, str]] = []
    idx = 0
    while idx < len(lines):
        raw = lines[idx]
        stripped = raw.lstrip()
        if not stripped or stripped.startswith("#"):
            idx += 1
            continue
        start_line = idx + 1
        joined, next_idx = _join_continuations(lines, idx)
        out.append((start_line, joined))
        idx = next_idx
        heredoc = _extract_quoted_heredoc(joined)
        if heredoc is not None:
            delim, strip_tabs = heredoc
            while idx < len(lines):
                cand = lines[idx].lstrip("\t") if strip_tabs else lines[idx]
                idx += 1
                if cand == delim:
                    break
    return out


def _detect_shell_wrappers(text: str) -> tuple[set[str], set[str]]:
    """Discover wrapper functions forwarding "$@" and functions wrapping blood (order-independent)."""
    extra_wrappers: set[str] = set()
    blood_wrappers: set[str] = set()
    fn_bodies: dict[str, str] = {}
    lines = text.splitlines()
    idx = 0
    n = len(lines)
    while idx < n:
        m = SH_FUNC_START_RE.match(lines[idx])
        if not m:
            idx += 1
            continue
        fn_name = m.group(1)
        depth = 0
        body_lines: list[str] = []
        j = idx
        while j < n:
            code = _strip_shell_comment(lines[j])
            body_lines.append(code)
            depth += code.count("{") - code.count("}")
            j += 1
            if depth <= 0:
                break
        body = "\n".join(body_lines)
        if '"$@"' in body or "$@" in body or '"${@}"' in body:
            fn_bodies[fn_name] = body
            if re.search(r'(?:^|[ \t;&|])(?:"?\$?\{?BLOOD\}?"?|blood)\b', body, re.M):
                blood_wrappers.add(fn_name)
            else:
                extra_wrappers.add(fn_name)
        idx = j

    # Fixed-point closure so chained wrappers defined in any order propagate cleanly.
    while extra_wrappers and blood_wrappers:
        promoted: list[str] = []
        bw_alt = "|".join(re.escape(name) for name in sorted(blood_wrappers))
        bw_re = re.compile(rf"(?:^|[ \t;&|])(?:{bw_alt})\b", re.M)
        for fn_name in sorted(extra_wrappers):
            if bw_re.search(fn_bodies[fn_name]):
                promoted.append(fn_name)
        if not promoted:
            break
        for fn_name in promoted:
            extra_wrappers.discard(fn_name)
            blood_wrappers.add(fn_name)
    return extra_wrappers, blood_wrappers


def _fold_yaml_block(block_lines: list[tuple[int, str]], style: str) -> list[tuple[int, str]]:
    """Convert raw YAML block-scalar lines into logical shell lines preserving start lines."""
    if style == "|":
        raw_text = "\n".join(txt for _, txt in block_lines)
        # Preserve original line numbers via mapping.
        out: list[tuple[int, str]] = []
        idx = 0
        while idx < len(block_lines):
            ln, txt = block_lines[idx]
            stripped = txt.lstrip()
            if not stripped or stripped.startswith("#"):
                idx += 1
                continue
            parts = [txt]
            while _ends_with_odd_backslash(parts[-1]) and idx + 1 < len(block_lines):
                parts[-1] = parts[-1][:-1]
                idx += 1
                parts.append(block_lines[idx][1])
            joined = " ".join(parts)
            out.append((ln, joined))
            idx += 1
            heredoc = _extract_quoted_heredoc(joined)
            if heredoc is not None:
                delim, strip_tabs = heredoc
                while idx < len(block_lines):
                    cand = block_lines[idx][1].lstrip("\t") if strip_tabs else block_lines[idx][1]
                    idx += 1
                    if cand == delim:
                        break
        _ = raw_text
        return out

    # Folded scalar ('>'): single newlines between non-blank unindented lines fold to spaces.
    folded: list[tuple[int, str]] = []
    cur_line: int | None = None
    cur_parts: list[str] = []
    for ln, txt in block_lines:
        if not txt.strip():
            if cur_parts and cur_line is not None:
                folded.append((cur_line, " ".join(cur_parts)))
                cur_parts = []
                cur_line = None
            continue
        is_more_indented = txt.startswith((" ", "\t"))
        if is_more_indented:
            if cur_parts and cur_line is not None:
                folded.append((cur_line, " ".join(cur_parts)))
                cur_parts = []
                cur_line = None
            folded.append((ln, txt))
        else:
            if cur_line is None:
                cur_line = ln
            cur_parts.append(txt.strip())
    if cur_parts and cur_line is not None:
        folded.append((cur_line, " ".join(cur_parts)))

    out_folded: list[tuple[int, str]] = []
    idx = 0
    while idx < len(folded):
        ln, txt = folded[idx]
        stripped = txt.lstrip()
        if not stripped or stripped.startswith("#"):
            idx += 1
            continue
        parts = [txt]
        while _ends_with_odd_backslash(parts[-1]) and idx + 1 < len(folded):
            parts[-1] = parts[-1][:-1]
            idx += 1
            parts.append(folded[idx][1])
        out_folded.append((ln, " ".join(parts)))
        idx += 1
    return out_folded


def _unquote_yaml_scalar(val: str) -> str:
    v = _strip_shell_comment(val).strip()
    if len(v) >= 2 and v[0] == '"' and v[-1] == '"':
        return v[1:-1]
    if len(v) >= 2 and v[0] == "'" and v[-1] == "'":
        return v[1:-1].replace("''", "'")
    return v


def _yaml_flow_scan_line(line: str, quote: str | None) -> tuple[int, str | None, str]:
    """Scan one YAML flow-mapping line for brace delta, quote state, and comment-stripped text."""
    delta = 0
    out_chars: list[str] = []
    i = 0
    n = len(line)
    while i < n:
        ch = line[i]
        if quote == "'":
            out_chars.append(ch)
            if ch == "'":
                if i + 1 < n and line[i + 1] == "'":
                    out_chars.append("'")
                    i += 2
                    continue
                quote = None
            i += 1
            continue
        if quote == '"':
            if ch == "\\" and i + 1 < n:
                out_chars.append(ch)
                out_chars.append(line[i + 1])
                i += 2
                continue
            out_chars.append(ch)
            if ch == '"':
                quote = None
            i += 1
            continue
        if ch == "#" and (i == 0 or line[i - 1] in " \t{,["):
            break
        if ch in ("'", '"'):
            quote = ch
            out_chars.append(ch)
            i += 1
            continue
        if ch == "{":
            delta += 1
        elif ch == "}":
            delta -= 1
        out_chars.append(ch)
        i += 1
    return delta, quote, "".join(out_chars)


def _parse_yaml_flow_mapping(flow_text: str, start_line: int) -> list[tuple[int, str, str]]:
    """Parse single-line or multiline YAML flow mapping '{ k1: v1, k2: v2 }' into (line, key, val)."""
    entries: list[tuple[int, str, str]] = []
    # Strip outer '{' and '}'
    inner = flow_text.strip()
    if inner.startswith("{"):
        inner = inner[1:]
    if inner.endswith("}"):
        inner = inner[:-1]
    cur_line = start_line
    buf: list[str] = []
    item_line = start_line
    quote: str | None = None
    depth = 0
    i = 0
    n = len(inner)

    def flush() -> None:
        raw_item = "".join(buf).strip()
        buf.clear()
        if not raw_item or ":" not in raw_item:
            return
        k, v = raw_item.split(":", 1)
        k = _unquote_yaml_scalar(k)
        if k:
            entries.append((item_line, k, _unquote_yaml_scalar(v)))

    while i < n:
        ch = inner[i]
        if ch == "\n":
            cur_line += 1
            if not buf:
                item_line = cur_line
            buf.append(" ")
            i += 1
            continue
        if quote == "'":
            buf.append(ch)
            if ch == "'":
                if i + 1 < n and inner[i + 1] == "'":
                    buf.append("'")
                    i += 2
                    continue
                quote = None
            i += 1
            continue
        if quote == '"':
            if ch == "\\" and i + 1 < n:
                buf.append(ch)
                buf.append(inner[i + 1])
                i += 2
                continue
            buf.append(ch)
            if ch == '"':
                quote = None
            i += 1
            continue
        if ch in ("'", '"'):
            if not buf:
                item_line = cur_line
            quote = ch
            buf.append(ch)
            i += 1
            continue
        if ch == "#" and (i == 0 or inner[i - 1] in " \t\n{,["):
            while i < n and inner[i] != "\n":
                i += 1
            continue
        if ch in "{[":
            depth += 1
            buf.append(ch)
            i += 1
            continue
        if ch in "}]":
            if depth > 0:
                depth -= 1
            buf.append(ch)
            i += 1
            continue
        if ch == "," and depth == 0:
            flush()
            item_line = cur_line
            i += 1
            continue
        if not buf and ch not in " \t\r":
            item_line = cur_line
        buf.append(ch)
        i += 1
    flush()
    return entries


def parse_workflow_envs(text: str) -> list[tuple[int, str, str]]:
    """Extract KEY: VALUE mappings from GitHub Actions env: blocks (block or flow mappings)."""
    lines = text.splitlines()
    out: list[tuple[int, str, str]] = []
    idx = 0
    while idx < len(lines):
        raw = lines[idx]
        stripped = raw.lstrip()
        if not stripped or stripped.startswith("#"):
            idx += 1
            continue
        m = YAML_KEY_RE.match(raw)
        if not m or m.group(2) != "env":
            idx += 1
            continue
        key_indent = len(m.group(1))
        val = _strip_shell_comment(m.group(3)).strip()
        if val.startswith("{"):
            flow_start_line = idx + 1
            delta, q_state, clean_first = _yaml_flow_scan_line(m.group(3).lstrip(), None)
            flow_parts = [clean_first]
            depth = delta
            idx += 1
            while (depth > 0 or q_state is not None) and idx < len(lines):
                d_line, q_state, clean_part = _yaml_flow_scan_line(lines[idx], q_state)
                flow_parts.append(clean_part)
                depth += d_line
                idx += 1
            out.extend(_parse_yaml_flow_mapping("\n".join(flow_parts), flow_start_line))
            continue
        if val:
            idx += 1
            continue
        idx += 1
        while idx < len(lines):
            sub = lines[idx]
            sub_stripped = sub.lstrip()
            if not sub_stripped or sub_stripped.startswith("#"):
                idx += 1
                continue
            sub_indent = len(sub) - len(sub_stripped)
            if sub_indent <= key_indent:
                break
            m_env = YAML_ENV_ITEM_RE.match(sub)
            if m_env:
                out.append((idx + 1, m_env.group(2), _unquote_yaml_scalar(m_env.group(3))))
            idx += 1
    return out


def parse_workflow_runs(text: str) -> list[tuple[int, str]]:
    """Extract shell lines from GitHub Actions run:/linux-command:/macos-command: entries."""
    run_keys = {"run", "linux-command", "macos-command", "linux-pre-command", "macos-pre-command"}
    lines = text.splitlines()
    out: list[tuple[int, str]] = []
    idx = 0
    while idx < len(lines):
        raw = lines[idx]
        stripped = raw.lstrip()
        if not stripped or stripped.startswith("#"):
            idx += 1
            continue
        m = YAML_KEY_RE.match(raw)
        if not m or m.group(2) not in run_keys:
            idx += 1
            continue
        key_indent = len(m.group(1))
        val = m.group(3).strip()
        m_blk = YAML_BLOCK_HEADER_RE.match(val)
        if m_blk:
            style = m_blk.group(1)
            explicit_indent = int(m_blk.group(2)) if m_blk.group(2) else None
            idx += 1
            block_lines: list[tuple[int, str]] = []
            block_indent: int | None = (key_indent + explicit_indent) if explicit_indent else None
            while idx < len(lines):
                sub = lines[idx]
                if not sub.strip():
                    block_lines.append((idx + 1, ""))
                    idx += 1
                    continue
                sub_indent = len(sub) - len(sub.lstrip(" "))
                if sub_indent <= key_indent:
                    break
                if block_indent is None:
                    block_indent = sub_indent
                if sub_indent < block_indent:
                    break
                block_lines.append((idx + 1, sub[block_indent:]))
                idx += 1
            out.extend(_fold_yaml_block(block_lines, style))
            continue
        if val:
            if (val.startswith('"') and val.endswith('"')) or (val.startswith("'") and val.endswith("'")):
                val = val[1:-1]
            else:
                val = _strip_shell_comment(val).strip()
            if val:
                out.append((idx + 1, val))
        idx += 1
    return out


def split_shell_commands(line: str) -> list[list[str]]:
    """Tokenise a shell line into separate simple commands with quote handling."""
    commands: list[list[str]] = []
    cur_cmd: list[str] = []
    buf: list[str] = []
    has_tok = False
    quote: str | None = None
    sub_depth = 0
    i = 0
    n = len(line)

    def flush_tok() -> None:
        nonlocal has_tok
        if has_tok or buf:
            cur_cmd.append("".join(buf))
            buf.clear()
            has_tok = False

    def flush_cmd() -> None:
        flush_tok()
        if cur_cmd:
            commands.append(list(cur_cmd))
            cur_cmd.clear()

    while i < n:
        ch = line[i]
        if quote == "'":
            if ch == "'":
                quote = None
            else:
                buf.append(ch)
            i += 1
            continue
        if quote == '"':
            if ch == "\\" and i + 1 < n and line[i + 1] in {'"', "\\", "$", "`"}:
                buf.append(line[i + 1])
                i += 2
                continue
            if ch == '"':
                quote = None
            else:
                buf.append(ch)
            i += 1
            continue
        if ch == "\\" and i + 1 < n:
            buf.append(line[i + 1])
            has_tok = True
            i += 2
            continue
        if ch == "'" or ch == '"':
            quote = ch
            has_tok = True
            i += 1
            continue
        if ch == "$" and i + 1 < n and line[i + 1] == "(":
            sub_depth += 1
            buf.append("$(")
            has_tok = True
            i += 2
            continue
        if sub_depth > 0:
            if ch == "(":
                sub_depth += 1
            elif ch == ")":
                sub_depth -= 1
            buf.append(ch)
            has_tok = True
            i += 1
            continue
        if ch == "#" and not has_tok and not buf:
            break
        if ch in " \t\r":
            flush_tok()
            i += 1
            continue
        if ch in ";\n":
            flush_cmd()
            i += 1
            continue
        if ch in "&|":
            flush_cmd()
            if i + 1 < n and line[i + 1] == ch:
                i += 2
            else:
                i += 1
            continue
        if ch in "()" and not has_tok and not buf:
            flush_cmd()
            i += 1
            continue
        buf.append(ch)
        has_tok = True
        i += 1
    flush_cmd()
    return commands


def _strip_command_prefixes(
    tokens: list[str], extra_wrappers: set[str] | None = None
) -> tuple[list[tuple[str, str]], list[str]]:
    """Strip leading env assignments and wrapper commands, returning (assignments, rest)."""
    wrappers = WRAPPER_COMMANDS | extra_wrappers if extra_wrappers else WRAPPER_COMMANDS
    assigns: list[tuple[str, str]] = []
    idx = 0
    while idx < len(tokens):
        tok = tokens[idx]
        if tok in SHELL_CONTROL_KEYWORDS:
            idx += 1
            continue
        m = ASSIGN_RE.match(tok)
        if m:
            assigns.append((m.group(1), m.group(2)))
            idx += 1
            continue
        if tok == "export":
            idx += 1
            while idx < len(tokens):
                m_exp = ASSIGN_RE.match(tokens[idx])
                if m_exp:
                    assigns.append((m_exp.group(1), m_exp.group(2)))
                    idx += 1
                elif tokens[idx].startswith("-"):
                    idx += 1
                else:
                    break
            return assigns, []
        if tok in wrappers:
            wrapper = tok
            idx += 1
            if wrapper == "env":
                while idx < len(tokens):
                    cur = tokens[idx]
                    if cur == "--":
                        idx += 1
                        break
                    if cur in {"-u", "-C", "-S"}:
                        idx += 2
                        continue
                    if cur.startswith("-"):
                        idx += 1
                        continue
                    m_env = ASSIGN_RE.match(cur)
                    if m_env:
                        assigns.append((m_env.group(1), m_env.group(2)))
                        idx += 1
                        continue
                    break
                continue
            if wrapper in {"timeout", "gtimeout"}:
                while idx < len(tokens) and tokens[idx].startswith("-"):
                    if tokens[idx] in {"-k", "-s", "--kill-after", "--signal"}:
                        idx += 2
                    else:
                        idx += 1
                if idx < len(tokens):
                    idx += 1
                continue
            if wrapper == "command":
                while idx < len(tokens) and tokens[idx] in {"-p", "-v", "-V"}:
                    idx += 1
                continue
            if wrapper == "nice":
                if idx < len(tokens) and tokens[idx] == "-n":
                    idx += 2
                continue
            continue
        break
    return assigns, tokens[idx:]


def _is_blood_exe(exe: str, blood_wrappers: set[str] | None = None) -> bool:
    if blood_wrappers and exe in blood_wrappers:
        return True
    base = os.path.basename(exe)
    if base in {"blood", "blood.exe", "blood.sh", "$(BLOOD)", "${BLOOD}", "$BLOOD"}:
        return True
    if exe in {"$(BLOOD)", "${BLOOD}", "$BLOOD"}:
        return True
    return False


def _is_output_cmd(rest: list[str]) -> bool:
    if not rest:
        return True
    return os.path.basename(rest[0]) in {"echo", "printf", ":"}


def _find_blood_db_flag_vals(rest: list[str], blood_wrappers: set[str] | None = None) -> list[str]:
    if not rest or not _is_blood_exe(rest[0], blood_wrappers):
        return []
    vals: list[str] = []
    idx = 1
    while idx < len(rest):
        tok = rest[idx]
        if tok == "--":
            break
        if tok == "--db" and idx + 1 < len(rest):
            vals.append(rest[idx + 1])
            idx += 2
            continue
        if tok.startswith("--db="):
            vals.append(tok[len("--db=") :])
        idx += 1
    return vals


def _find_blood_test_file_args(rest: list[str], blood_wrappers: set[str] | None = None) -> list[str]:
    if not rest or not _is_blood_exe(rest[0], blood_wrappers):
        return []
    idx = 1
    while idx < len(rest):
        tok = rest[idx]
        if tok == "--":
            idx += 1
            break
        if tok in GLOBAL_BLOOD_VALUE_FLAGS:
            idx += 2
            continue
        if tok.startswith("-"):
            idx += 1
            continue
        break
    if idx >= len(rest) or rest[idx] != "test":
        return []
    idx += 1
    bad: list[str] = []
    after_dd = False
    while idx < len(rest):
        tok = rest[idx]
        if not after_dd:
            if tok == "--":
                after_dd = True
                idx += 1
                continue
            if tok in TEST_VALUE_FLAGS:
                idx += 2
                continue
            if tok.startswith("-"):
                idx += 1
                continue
        if tok.endswith(".blood"):
            bad.append(tok)
        idx += 1
    return bad


def _has_full_lto_or_wasm_opt(assigns: list[tuple[str, str]], rest: list[str]) -> str | None:
    for name, val in assigns:
        if name == "BLOOD_LTO" and val == "full":
            return "sets BLOOD_LTO=full in dev target"
        if name == "BLOOD_OPT" and val == "3":
            return "sets BLOOD_OPT=3 in dev target"
    if not rest or _is_output_cmd(rest):
        return None
    if os.path.basename(rest[0]) == "wasm-opt":
        return "invokes wasm-opt in dev target"
    for i, tok in enumerate(rest):
        if tok == "--lto=full":
            return "passes --lto=full in dev target"
        if tok == "--lto" and i + 1 < len(rest) and rest[i + 1] == "full":
            return "passes --lto full in dev target"
    return None


def _has_vm_engine(assigns: list[tuple[str, str]], rest: list[str]) -> str | None:
    for name, val in assigns:
        if name == "BLOOD_TEST_VM" and val == "1":
            return "sets BLOOD_TEST_VM=1"
    if _is_output_cmd(rest):
        return None
    for i, tok in enumerate(rest):
        if tok == "--engine=vm":
            return "passes --engine=vm"
        if tok == "--engine" and i + 1 < len(rest) and rest[i + 1] == "vm":
            return "passes --engine vm"
    return None


def _value_uses_temp_var(val: str, temp_vars: set[str]) -> bool:
    if "mktemp" in val:
        return True
    for m in VAR_REF_RE.finditer(val):
        if m.group(1) in temp_vars:
            return True
    return False


CHECKOUT_PATH_TOKENS = ("$ROOT", "${ROOT}", "$(CURDIR)", "${CURDIR}", "$(pwd)", "`pwd`", "$PWD", "${PWD}")


def _is_relative_db_path(val: str) -> bool:
    if not val:
        return False
    if val.startswith(("/", "~", "$")):
        return False
    return True


def _value_uses_checkout_path(val: str, checkout_vars: set[str]) -> bool:
    if any(tok in val for tok in CHECKOUT_PATH_TOKENS):
        return True
    if val.startswith("./") or val.startswith("build/"):
        return True
    for m in VAR_REF_RE.finditer(val):
        if m.group(1) in checkout_vars:
            return True
    return False


def _blood_db_ephemeral_reason(
    val: str, temp_vars: set[str], checkout_vars: set[str] | None = None
) -> str | None:
    if "mktemp" in val or _value_uses_temp_var(val, temp_vars):
        return f"BLOOD_DB uses mktemp/ephemeral temp path ({val})"
    if "/tmp/blood-db-" in val:
        return f"BLOOD_DB uses ephemeral /tmp/blood-db-* path ({val})"
    if any(tok in val for tok in CHECKOUT_PATH_TOKENS):
        return f"BLOOD_DB placed inside repo checkout ({val})"
    if checkout_vars and _value_uses_temp_var(val, checkout_vars):
        return f"BLOOD_DB placed inside repo checkout via variable ({val})"
    if _is_relative_db_path(val):
        return f"BLOOD_DB uses relative in-checkout path ({val})"
    return None


BLOOD_LEX_FAST_RE = re.compile(
    r"(?P<comment>//[^\n]*)"
    r'|(?P<str>"(?:[^"\\]|\\.)*")'
    r"|(?P<char>'(?:[^'\\\n]|\\.)')"
)

BLOOD_LEX_RE = re.compile(
    r"(?P<comment>//[^\n]*)"
    r"|(?P<bcomment>/\*[\s\S]*?\*/)"
    r'|(?P<raw>(?<![A-Za-z0-9_])r(?=["#])(?P<rh>#*)"[\s\S]*?"(?P=rh))'
    r'|(?P<triple>"""[\s\S]*?""")'
    r'|(?P<str>"(?:[^"\\]|\\.)*")'
    r"|(?P<char>'(?:[^'\\\n]|\\.)')"
)


def _blank_str_preserve_nl(s: str) -> str:
    if "\n" not in s:
        return " " * len(s)
    return "\n".join(" " * len(part) for part in s.split("\n"))


def _mask_interpolated_string(s: str) -> str:
    """Blank string text outside ${...} interpolations, preserving code inside ${...}."""
    if "${" not in s:
        return _blank_str_preserve_nl(s)
    out = ["\n" if ch == "\n" else " " for ch in s]
    n = len(s)
    i = 0
    while i < n:
        if s[i] == "\\":
            i += 2
            continue
        if s[i] == "$" and i + 1 < n and s[i + 1] == "{":
            # Find matching '}' inside interpolation, respecting nested braces/strings/comments.
            start = i + 2
            depth = 1
            j = start
            in_q: str | None = None
            while j < n and depth > 0:
                c = s[j]
                if in_q is not None:
                    if c == "\\" and j + 1 < n:
                        j += 2
                        continue
                    if c == in_q:
                        in_q = None
                    j += 1
                    continue
                if c == "/" and j + 1 < n and s[j + 1] == "/":
                    while j < n and s[j] != "\n":
                        j += 1
                    continue
                if c in ('"', "'"):
                    in_q = c
                    j += 1
                    continue
                if c == "{":
                    depth += 1
                elif c == "}":
                    depth -= 1
                    if depth == 0:
                        break
                j += 1
            inner_raw = s[start:j]
            if "//" in inner_raw or '"' in inner_raw or "'" in inner_raw:
                inner = strip_blood_comments_and_literals(inner_raw)
            else:
                inner = inner_raw
            out[start:j] = list(inner)
            i = j + 1
            continue
        i += 1
    return "".join(out)


def _blood_lex_repl(match: re.Match[str]) -> str:
    kind = match.lastgroup
    s = match.group(0)
    if kind in ("str", "triple"):
        return _mask_interpolated_string(s)
    return _blank_str_preserve_nl(s)


def strip_blood_comments_and_literals(text: str) -> str:
    """Replace Blood comments and literal text with spaces, preserving newlines and ${...}."""
    if "/*" not in text and '"""' not in text and 'r"' not in text and "r#" not in text:
        return BLOOD_LEX_FAST_RE.sub(_blood_lex_repl, text)
    return BLOOD_LEX_RE.sub(_blood_lex_repl, text)


BRACE_RE = re.compile(r"[{}]")
PAREN_RE = re.compile(r"[()]")
HEADER_TOK_RE = re.compile(r"[A-Za-z_][A-Za-z0-9_]*|[(){}]")


def _skip_balanced(text: str, open_idx: int, open_ch: str, close_ch: str) -> int:
    pat = BRACE_RE if open_ch == "{" else PAREN_RE
    depth = 0
    for m in pat.finditer(text, open_idx):
        if m.group(0) == open_ch:
            depth += 1
        else:
            depth -= 1
            if depth == 0:
                return m.start()
    return -1


def _iter_fn_decls(stripped: str):
    """Yield (fn_name, start_off, open_brace_idx, close_brace_idx) for Blood fn definitions."""
    for fm in FN_DECL_RE.finditer(stripped):
        line_start = stripped.rfind("\n", 0, fm.start()) + 1
        prefix = stripped[line_start : fm.start()]
        if not FN_LINE_PREFIX_RE.match(prefix):
            continue
        close_paren = _skip_balanced(stripped, fm.end() - 1, "(", ")")
        if close_paren < 0:
            continue
        open_idx = _find_body_open_brace(stripped, close_paren + 1)
        if open_idx < 0:
            continue
        # Reject extern service fn stubs like `fn ping() -> i32 = "ping"` (have '=' before next '{').
        sig_tail = stripped[close_paren + 1 : open_idx]
        if "=" in sig_tail:
            continue
        close_idx = _skip_balanced(stripped, open_idx, "{", "}")
        if close_idx < 0:
            continue
        yield fm.group(1), line_start, open_idx, close_idx


def _find_body_open_brace(stripped: str, start_idx: int) -> int:
    """Find the opening '{' of a Blood fn or test body, skipping needs/fails/effects braces."""
    paren_depth = 0
    prev_word = ""
    skip_until = -1
    for m in HEADER_TOK_RE.finditer(stripped, start_idx):
        if m.start() < skip_until:
            continue
        tok = m.group(0)
        if tok == "(":
            paren_depth += 1
        elif tok == ")":
            if paren_depth > 0:
                paren_depth -= 1
        elif tok == "{" and paren_depth == 0:
            if prev_word in {"needs", "fails", "effects"}:
                close = _skip_balanced(stripped, m.start(), "{", "}")
                if close < 0:
                    return -1
                skip_until = close + 1
                prev_word = ""
                continue
            return m.start()
        elif tok != "}" and tok != "{":
            prev_word = tok
    return -1


def _collect_preceding_tags(raw: str, stripped: str, test_kw_off: int) -> set[str]:
    """Walk backward from the 'test' keyword across contiguous @attr(...) attributes only."""
    tags: set[str] = set()
    pos = test_kw_off
    while pos > 0:
        while pos > 0 and stripped[pos - 1].isspace():
            pos -= 1
        if pos == 0 or stripped[pos - 1] != ")":
            break
        # Find matching '(' walking backward in stripped (comments/strings already blanked).
        close_p = pos - 1
        depth = 1
        k = close_p - 1
        while k >= 0 and depth > 0:
            ch = stripped[k]
            if ch == ")":
                depth += 1
            elif ch == "(":
                depth -= 1
            k -= 1
        if depth != 0:
            break
        open_p = k + 1
        # Check immediately preceding @tag / @skip / @timeout / @target token.
        name_end = open_p
        while name_end > 0 and stripped[name_end - 1].isspace():
            name_end -= 1
        name_start = name_end
        while name_start > 0 and (stripped[name_start - 1].isalnum() or stripped[name_start - 1] in "_@"):
            name_start -= 1
        attr_tok = stripped[name_start:name_end]
        if not ATTR_NAME_RE.match(attr_tok):
            break
        if attr_tok == "@tag":
            for m_tag in TAG_ARG_RE.finditer(raw[open_p + 1 : close_p]):
                tag_val = m_tag.group("tag")
                if tag_val is not None:
                    tags.add(tag_val)
        pos = name_start
    return tags


def _line_offsets(text: str) -> list[int]:
    offsets = [0]
    pos = text.find("\n")
    while pos != -1:
        offsets.append(pos + 1)
        pos = text.find("\n", pos + 1)
    return offsets


def _check_shell_command_list(
    rel: str,
    line_no: int,
    line: str,
    findings: list[Finding],
    *,
    is_dev_target: bool = False,
    target_name: str = "",
    check_build_android_cc: bool = False,
    temp_vars: set[str],
    checkout_vars: set[str],
    extra_wrappers: set[str] | None = None,
    blood_wrappers: set[str] | None = None,
) -> None:
    for cmd in split_shell_commands(line):
        assigns, rest = _strip_command_prefixes(cmd, extra_wrappers)
        for name, val in assigns:
            if _value_uses_temp_var(val, temp_vars):
                temp_vars.add(name)
            if _value_uses_checkout_path(val, checkout_vars):
                checkout_vars.add(name)
            if name == "BLOOD_DB":
                reason = _blood_db_ephemeral_reason(val, temp_vars, checkout_vars)
                if reason:
                    findings.append(Finding("no-ephemeral-blood-db", rel, line_no, reason))
            if check_build_android_cc and name == "BLOOD_CC":
                if _value_uses_temp_var(val, temp_vars):
                    findings.append(
                        Finding(
                            "no-ephemeral-blood-db",
                            rel,
                            line_no,
                            f"build-android-server.sh sets BLOOD_CC from mktemp/temp wrapper ({val})",
                        )
                    )
        for db_val in _find_blood_db_flag_vals(rest, blood_wrappers):
            reason = _blood_db_ephemeral_reason(db_val, temp_vars, checkout_vars)
            if reason:
                findings.append(Finding("no-ephemeral-blood-db", rel, line_no, reason))
        if is_dev_target:
            lto_err = _has_full_lto_or_wasm_opt(assigns, rest)
            if lto_err:
                findings.append(Finding("no-full-lto-in-dev", rel, line_no, f"target '{target_name}' {lto_err}"))
        for bad_file in _find_blood_test_file_args(rest, blood_wrappers):
            findings.append(
                Finding(
                    "no-file-level-blood-test",
                    rel,
                    line_no,
                    f"blood test targets .blood file '{bad_file}' instead of package directory",
                )
            )
        vm_err = _has_vm_engine(assigns, rest)
        if vm_err:
            findings.append(Finding("no-vm-engine-on-sim-pkgs", rel, line_no, vm_err))


def check_makefile(root: pathlib.Path, findings: list[Finding]) -> None:
    mk = root / "Makefile"
    if not mk.is_file():
        return
    rel = _rel(root, mk)
    text = mk.read_text(encoding="utf-8", errors="ignore")
    parsed = parse_makefile(text)

    global_temp_vars: set[str] = set()
    global_checkout_vars: set[str] = set()
    for line_no, var_name, val in parsed.global_vars:
        if _value_uses_temp_var(val, global_temp_vars):
            global_temp_vars.add(var_name)
        if _value_uses_checkout_path(val, global_checkout_vars):
            global_checkout_vars.add(var_name)
        if var_name == "BLOOD_LTO" and val == "full":
            findings.append(
                Finding("no-full-lto-in-dev", rel, line_no, "Makefile sets global BLOOD_LTO=full")
            )
        elif var_name == "BLOOD_OPT" and val == "3":
            findings.append(
                Finding("no-full-lto-in-dev", rel, line_no, "Makefile sets global BLOOD_OPT=3")
            )
        elif var_name == "BLOOD_DB":
            reason = _blood_db_ephemeral_reason(val, global_temp_vars, global_checkout_vars)
            if reason:
                findings.append(Finding("no-ephemeral-blood-db", rel, line_no, reason))
        elif var_name == "BLOOD_TEST_VM" and val == "1":
            findings.append(
                Finding("no-vm-engine-on-sim-pkgs", rel, line_no, "Makefile sets global BLOOD_TEST_VM=1")
            )

    for target, line_no, var_name, val in parsed.target_vars:
        if target in DEV_MAKE_TARGETS:
            if var_name == "BLOOD_LTO" and val == "full":
                findings.append(
                    Finding("no-full-lto-in-dev", rel, line_no, f"target '{target}' sets BLOOD_LTO=full")
                )
            elif var_name == "BLOOD_OPT" and val == "3":
                findings.append(
                    Finding("no-full-lto-in-dev", rel, line_no, f"target '{target}' sets BLOOD_OPT=3")
                )
        if var_name == "BLOOD_DB":
            reason = _blood_db_ephemeral_reason(val, global_temp_vars, global_checkout_vars)
            if reason:
                findings.append(Finding("no-ephemeral-blood-db", rel, line_no, reason))
        if var_name == "BLOOD_TEST_VM" and val == "1":
            findings.append(
                Finding("no-vm-engine-on-sim-pkgs", rel, line_no, f"target '{target}' sets BLOOD_TEST_VM=1")
            )

    def _expand_make_call_args(line: str, macro_name: str, args: tuple[str, ...]) -> str:
        def _repl(m: re.Match[str]) -> str:
            idx_s = m.group(1) if m.group(1) is not None else m.group(2)
            idx_n = int(idx_s)
            if idx_n == 0:
                return macro_name
            if 1 <= idx_n <= len(args):
                return args[idx_n - 1]
            return ""

        return MAKE_PARAM_REF_RE.sub(_repl, line)

    checked_defines: set[tuple[str, str, tuple[str, ...]]] = set()
    for target, line_no, recipe in parsed.recipes:
        is_dev = target in DEV_MAKE_TARGETS
        temp_vars: set[str] = set(global_temp_vars)
        checkout_vars: set[str] = set(global_checkout_vars)
        _check_shell_command_list(
            rel,
            line_no,
            recipe,
            findings,
            is_dev_target=is_dev,
            target_name=target,
            temp_vars=temp_vars,
            checkout_vars=checkout_vars,
        )
        # Inspect define NAME...endef bodies only when invoked via $(NAME)/$(call NAME,...) by a target.
        invocations: list[tuple[str, tuple[str, ...]]] = []
        for m_call in MAKE_CALL_ARGS_RE.finditer(recipe):
            m_name = m_call.group(1) or m_call.group(3)
            raw_args = m_call.group(2) if m_call.group(1) is not None else m_call.group(4)
            if m_name and m_name in parsed.defines:
                call_args = tuple(a.strip() for a in raw_args.split(",")) if raw_args is not None else ()
                invocations.append((m_name, call_args))
        for m_ref in MAKE_CALL_REF_RE.finditer(recipe):
            macro_name = m_ref.group(1)
            if macro_name in parsed.defines and not any(n == macro_name for n, _ in invocations):
                invocations.append((macro_name, ()))
        for macro_name, call_args in invocations:
            key = (target, macro_name, call_args)
            if key in checked_defines:
                continue
            checked_defines.add(key)
            d_temp: set[str] = set(global_temp_vars)
            d_checkout: set[str] = set(global_checkout_vars)
            for d_ln, d_raw in parsed.defines[macro_name]:
                d_line = d_raw.lstrip("\t ")
                while d_line and d_line[0] in "@-+":
                    d_line = d_line[1:].lstrip(" \t")
                if not d_line or d_line.startswith("#"):
                    continue
                if call_args:
                    d_line = _expand_make_call_args(d_line, macro_name, call_args)
                _check_shell_command_list(
                    rel,
                    d_ln,
                    d_line,
                    findings,
                    is_dev_target=is_dev,
                    target_name=f"{target} (via define {macro_name})",
                    temp_vars=d_temp,
                    checkout_vars=d_checkout,
                )


def check_scripts(root: pathlib.Path, findings: list[Finding]) -> None:
    scripts_dir = root / "scripts"
    if not scripts_dir.is_dir():
        return
    for sh in sorted(scripts_dir.glob("*.sh")):
        rel = _rel(root, sh)
        text = sh.read_text(encoding="utf-8", errors="ignore")
        extra_wrappers, blood_wrappers = _detect_shell_wrappers(text)
        temp_vars: set[str] = set()
        checkout_vars: set[str] = set()
        for line_no, line in parse_shell_lines(text):
            if not (
                "blood" in line
                or "BLOOD" in line
                or "mktemp" in line
                or "--engine" in line
                or "--db" in line
                or "ROOT" in line
                or "CURDIR" in line
                or "PWD" in line
                or "pwd" in line
                or (temp_vars and any(tv in line for tv in temp_vars))
                or (checkout_vars and any(cv in line for cv in checkout_vars))
                or (blood_wrappers and any(bw in line for bw in blood_wrappers))
            ):
                continue
            _check_shell_command_list(
                rel,
                line_no,
                line,
                findings,
                check_build_android_cc=(sh.name == "build-android-server.sh"),
                temp_vars=temp_vars,
                checkout_vars=checkout_vars,
                extra_wrappers=extra_wrappers,
                blood_wrappers=blood_wrappers,
            )


def check_workflows(root: pathlib.Path, findings: list[Finding]) -> None:
    wf_dir = root / ".github/workflows"
    if not wf_dir.is_dir():
        return
    wf_files = sorted(list(wf_dir.glob("*.yml")) + list(wf_dir.glob("*.yaml")))
    for wf in wf_files:
        rel = _rel(root, wf)
        text = wf.read_text(encoding="utf-8", errors="ignore")
        stem_lower = wf.stem.lower()
        is_dev_wf = ("release" not in stem_lower) and ("dist" not in stem_lower)
        temp_vars: set[str] = set()
        checkout_vars: set[str] = set()
        for line_no, key, val in parse_workflow_envs(text):
            if _value_uses_temp_var(val, temp_vars):
                temp_vars.add(key)
            if _value_uses_checkout_path(val, checkout_vars):
                checkout_vars.add(key)
            if key == "BLOOD_TEST_VM" and val == "1":
                findings.append(
                    Finding("no-vm-engine-on-sim-pkgs", rel, line_no, "workflow env sets BLOOD_TEST_VM=1")
                )
            elif is_dev_wf and key == "BLOOD_LTO" and val == "full":
                findings.append(
                    Finding("no-full-lto-in-dev", rel, line_no, "workflow env sets BLOOD_LTO=full")
                )
            elif is_dev_wf and key == "BLOOD_OPT" and val == "3":
                findings.append(
                    Finding("no-full-lto-in-dev", rel, line_no, "workflow env sets BLOOD_OPT=3")
                )
            elif key == "BLOOD_DB":
                reason = _blood_db_ephemeral_reason(val, temp_vars, checkout_vars)
                if reason:
                    findings.append(Finding("no-ephemeral-blood-db", rel, line_no, reason))
        for line_no, line in parse_workflow_runs(text):
            _check_shell_command_list(
                rel,
                line_no,
                line,
                findings,
                is_dev_target=is_dev_wf,
                target_name=wf.name,
                temp_vars=temp_vars,
                checkout_vars=checkout_vars,
            )


def _find_direct_uncacheable_reasons(
    body_stripped: str, uncached_re: re.Pattern[str], fast_tokens: tuple[str, ...]
) -> list[str]:
    if not any(tok in body_stripped for tok in fast_tokens):
        return []
    svc_hits: set[str] = set()
    saw_now = False
    saw_fork = False
    saw_libc = False
    for m in uncached_re.finditer(body_stripped):
        grp = m.lastgroup
        if grp == "svc":
            svc_hits.add(m.group(0))
        elif grp == "libc":
            saw_libc = True
        elif grp == "now":
            saw_now = True
        elif grp == "fork":
            saw_fork = True
    reasons: list[str] = [f"extern service {s}" for s in sorted(svc_hits)]
    if saw_libc:
        reasons.append("stdlib extern service std.os.Libc")
    if saw_now:
        reasons.append("std.perf.now_ns")
    if saw_fork:
        reasons.append("fork {")
    return reasons


def check_tag_uncacheable_tests(root: pathlib.Path, findings: list[Finding]) -> None:
    pkg_dir = root / "pkg"
    if not pkg_dir.is_dir():
        return
    files_by_pkg: dict[pathlib.Path, list[pathlib.Path]] = {}
    for dirpath, dirnames, filenames in os.walk(pkg_dir):
        dirnames[:] = sorted(d for d in dirnames if d not in {"sysroot_inc", ".git", "build", "target"})
        dp = pathlib.Path(dirpath)
        rel_parts = dp.relative_to(pkg_dir).parts
        pkg_key = pkg_dir / rel_parts[0] if rel_parts else pkg_dir
        for fn in sorted(filenames):
            if fn.endswith(".blood"):
                files_by_pkg.setdefault(pkg_key, []).append(dp / fn)

    raw_by_file: dict[pathlib.Path, str] = {}
    extern_services: set[str] = set()
    for pkg_files in files_by_pkg.values():
        for p in pkg_files:
            raw = p.read_text(encoding="utf-8", errors="ignore")
            raw_by_file[p] = raw
            if "extern" in raw and EXTERN_SVC_RE.search(raw) is not None:
                stripped_ext = strip_blood_comments_and_literals(raw)
                for m in EXTERN_SVC_RE.finditer(stripped_ext):
                    extern_services.add(m.group(1))

    reason_parts = [
        r"(?P<fork>\bfork\s*\{)",
        r"(?P<now>(?<![A-Za-z0-9_.])std\.perf\.now_ns\b)",
        r"(?P<libc>(?<![A-Za-z0-9_.])std\.os\.Libc\b)",
    ]
    if extern_services:
        svc_alt = "|".join(re.escape(name) for name in sorted(extern_services))
        reason_parts.append(rf"(?P<svc>\b(?:{svc_alt})\b)")
    uncached_re = re.compile("|".join(reason_parts))

    fast_uncached_tokens = ("std.perf.now_ns", "std.os.Libc", *sorted(extern_services))
    direct_fast_tokens = ("fork", *fast_uncached_tokens)
    fork_re = re.compile(r"\bfork\s*\{")

    def _has_uncached_raw(txt: str) -> bool:
        if any(tok in txt for tok in fast_uncached_tokens):
            return True
        return "fork" in txt and fork_re.search(txt) is not None

    for pkg_key, pkg_files in sorted(files_by_pkg.items()):
        has_uncached_tok = any(_has_uncached_raw(raw_by_file[p]) for p in pkg_files)
        has_seed_tok = any("seed" in raw_by_file[p] and SEED_PARAM_RE.search(raw_by_file[p]) is not None for p in pkg_files)
        if not has_uncached_tok and not has_seed_tok:
            continue
        if not any('test "' in raw_by_file[p] for p in pkg_files):
            continue

        stripped_pkg: dict[pathlib.Path, str] = {}
        # Collect intra-package fn definitions and their callee sets only when an uncacheable token exists in pkg.
        call_ident_re = re.compile(r"\b([A-Za-z_][A-Za-z0-9_]*)\s*(?:<[^>\n]*>)?\s*\(")
        fn_callees: dict[str, set[str]] = {}
        uncacheable_fns: dict[str, str] = {}
        uncacheable_short: dict[str, str] = {}
        for p in pkg_files:
            raw = raw_by_file[p]
            if not has_uncached_tok and 'test "' not in raw:
                continue
            stripped = strip_blood_comments_and_literals(raw)
            stripped_pkg[p] = stripped
            if not has_uncached_tok:
                continue
            for fn_name, _start_off, open_idx, close_idx in _iter_fn_decls(stripped):
                body = stripped[open_idx + 1 : close_idx]
                direct = _find_direct_uncacheable_reasons(body, uncached_re, direct_fast_tokens)
                if direct:
                    if fn_name not in uncacheable_fns:
                        uncacheable_fns[fn_name] = direct[0]
                        short = fn_name.rsplit(".", 1)[-1]
                        uncacheable_short.setdefault(short, direct[0])
                else:
                    fn_callees.setdefault(fn_name, set()).update(call_ident_re.findall(body))

        # Fixed-point call-graph closure across intra-package helper functions via set intersection.
        while uncacheable_short:
            added = False
            for fname, callees in fn_callees.items():
                if fname in uncacheable_fns:
                    continue
                hit_set = callees.intersection(uncacheable_short)
                if hit_set:
                    callee = sorted(hit_set)[0]
                    reason = f"helper {callee} ({uncacheable_short[callee]})"
                    uncacheable_fns[fname] = reason
                    short = fname.rsplit(".", 1)[-1]
                    uncacheable_short.setdefault(short, reason)
                    added = True
            if not added:
                break

        for p in pkg_files:
            raw = raw_by_file[p]
            if 'test "' not in raw:
                continue
            stripped = stripped_pkg[p]
            offsets = _line_offsets(raw)
            rel = _rel(root, p)
            for tm_decl in TEST_DECL_RE.finditer(raw):
                test_kw_off = raw.find("test", tm_decl.start(), tm_decl.end())
                if test_kw_off < 0:
                    continue
                if stripped[test_kw_off : test_kw_off + 4] != "test":
                    continue
                line_no = bisect_right(offsets, test_kw_off)
                tags = _collect_preceding_tags(raw, stripped, test_kw_off)
                open_idx = _find_body_open_brace(stripped, test_kw_off + 4)
                if open_idx < 0:
                    continue
                close_idx = _skip_balanced(stripped, open_idx, "{", "}")
                if close_idx < 0:
                    continue
                header_stripped = stripped[test_kw_off:open_idx]
                body_stripped = stripped[open_idx + 1 : close_idx]
                needs_fuzz = bool(SEED_PARAM_RE.search(header_stripped))
                if needs_fuzz:
                    if "fuzz" not in tags:
                        findings.append(
                            Finding(
                                "tag-uncacheable-tests",
                                rel,
                                line_no,
                                'fuzz test with (seed: u64) missing @tag("fuzz")',
                            )
                        )
                    continue
                if "uncached" in tags or "fuzz" in tags:
                    continue
                reasons = _find_direct_uncacheable_reasons(body_stripped, uncached_re, direct_fast_tokens)
                if not reasons and uncacheable_short:
                    for callee in call_ident_re.findall(body_stripped):
                        if callee in uncacheable_short:
                            reasons.append(f"calls {callee} ({uncacheable_short[callee]})")
                            break
                if reasons:
                    findings.append(
                        Finding(
                            "tag-uncacheable-tests",
                            rel,
                            line_no,
                            f'uncacheable test ({", ".join(reasons)}) missing @tag("uncached")',
                        )
                    )


def _strict_json_loads(text: str) -> object:
    def reject_dups(pairs: list[tuple[str, object]]) -> dict[str, object]:
        obj: dict[str, object] = {}
        for k, v in pairs:
            if k in obj:
                raise ValueError(f"duplicate JSON key '{k}'")
            obj[k] = v
        return obj

    def reject_const(tok: str) -> object:
        raise ValueError(f"non-standard JSON constant '{tok}'")

    return json.loads(text, object_pairs_hook=reject_dups, parse_constant=reject_const)


def check_lint_allowlist(root: pathlib.Path, findings: list[Finding]) -> None:
    cfg = root / "blood-lint.json"
    if not cfg.is_file():
        return
    rel = _rel(root, cfg)
    try:
        data = _strict_json_loads(cfg.read_text(encoding="utf-8"))
    except json.JSONDecodeError as exc:
        findings.append(Finding("no-lint-allowlist-regressions", rel, exc.lineno, f"invalid JSON: {exc.msg}"))
        return
    except ValueError as exc:
        findings.append(Finding("no-lint-allowlist-regressions", rel, 1, f"invalid JSON: {exc}"))
        return
    if not isinstance(data, dict):
        findings.append(Finding("no-lint-allowlist-regressions", rel, 1, "blood-lint.json must be a JSON object"))
        return
    if "allow" in data:
        allow_val = data["allow"]
        if not isinstance(allow_val, list) or len(allow_val) != 0:
            findings.append(
                Finding(
                    "no-lint-allowlist-regressions",
                    rel,
                    1,
                    f'"allow" must be an empty list [], got {allow_val!r}',
                )
            )


FILE_SIZE_CAP = 750
FILE_SIZE_OWED_REL = "scripts/file-size-owed.json"


def check_mirror_monolith(root: pathlib.Path, findings: list[Finding]) -> None:
    apps_dir = root / "apps/hydraulics"
    if apps_dir.is_dir():
        for p in sorted(apps_dir.glob("mirror*.blood")):
            if p.name.endswith("_tests.blood"):
                continue
            raw = p.read_text(encoding="utf-8", errors="ignore")
            stripped = strip_blood_comments_and_literals(raw)
            offsets = _line_offsets(stripped)
            rel = _rel(root, p)
            for fn_name, start_off, _open_idx, close_idx in _iter_fn_decls(stripped):
                start_line = bisect_right(offsets, start_off)
                end_line = bisect_right(offsets, close_idx)
                span = end_line - start_line + 1
                if span > 500:
                    findings.append(
                        Finding(
                            "no-monolithic-mirror-regression",
                            rel,
                            start_line,
                            f"function '{fn_name}' is {span} lines (limit 500)",
                        )
                    )

    owed_path = root / FILE_SIZE_OWED_REL
    owed: dict[str, int] = {}
    if owed_path.exists() or owed_path.is_symlink():
        try:
            data = _strict_json_loads(owed_path.read_text(encoding="utf-8"))
        except json.JSONDecodeError as exc:
            findings.append(Finding("no-monolithic-mirror-regression", FILE_SIZE_OWED_REL, exc.lineno, f"invalid JSON: {exc.msg}"))
            return
        except (OSError, ValueError) as exc:
            findings.append(Finding("no-monolithic-mirror-regression", FILE_SIZE_OWED_REL, 1, f"invalid JSON: {exc}"))
            return
        if not isinstance(data, dict):
            findings.append(Finding("no-monolithic-mirror-regression", FILE_SIZE_OWED_REL, 1, f"{FILE_SIZE_OWED_REL} must be a JSON object"))
            return
        for key, val in data.items():
            if not isinstance(val, int) or isinstance(val, bool) or val <= FILE_SIZE_CAP:
                findings.append(
                    Finding(
                        "no-monolithic-mirror-regression",
                        FILE_SIZE_OWED_REL,
                        1,
                        f"ceiling for {key!r} must be an integer > {FILE_SIZE_CAP}, got {val!r}",
                    )
                )
                continue
            owed[key] = val

    skip_dirs = {".git", "upstream", "build", ".cache", "target"}
    for p in sorted(root.rglob("*.blood")):
        if any(part in skip_dirs for part in p.parts):
            continue
        rel = _rel(root, p)
        lines = p.read_bytes().count(b"\n")
        cap = owed.get(rel, FILE_SIZE_CAP)
        if lines > cap:
            if rel in owed:
                msg = f"{rel} has {lines} lines (owed ceiling {cap}; oversized files may only shrink)"
            else:
                msg = f"{rel} has {lines} lines (new file cap {FILE_SIZE_CAP})"
            findings.append(Finding("no-monolithic-mirror-regression", rel, 1, msg))


def check_agents_docs(root: pathlib.Path, findings: list[Finding]) -> None:
    agents = root / "AGENTS.md"
    if not agents.is_file():
        findings.append(Finding("agents-docs-sync", "AGENTS.md", 1, "AGENTS.md is missing"))
        return
    text = agents.read_text(encoding="utf-8", errors="ignore")
    for token in REQUIRED_AGENTS_TOKENS:
        if not re.search(rf"(?<![A-Za-z0-9_-]){re.escape(token)}(?![A-Za-z0-9_-])", text):
            findings.append(
                Finding("agents-docs-sync", "AGENTS.md", 1, f"AGENTS.md missing required reference '{token}'")
            )


def run_all_checks(root: pathlib.Path) -> list[Finding]:
    findings: list[Finding] = []
    check_makefile(root, findings)
    check_scripts(root, findings)
    check_workflows(root, findings)
    check_tag_uncacheable_tests(root, findings)
    check_lint_allowlist(root, findings)
    check_mirror_monolith(root, findings)
    check_agents_docs(root, findings)
    return findings


def _write_clean_fixture(root: pathlib.Path) -> None:
    (root / "scripts").mkdir(parents=True, exist_ok=True)
    (root / ".github/workflows").mkdir(parents=True, exist_ok=True)
    (root / "pkg/core").mkdir(parents=True, exist_ok=True)
    (root / "pkg/media_native").mkdir(parents=True, exist_ok=True)
    (root / "apps/hydraulics").mkdir(parents=True, exist_ok=True)

    (root / "Makefile").write_text(
        "\n".join(
            [
                "BLOOD ?= blood",
                "fast:",
                '\t"$(BLOOD)" test --dev --skip-tag fuzz,uncached,slow pkg/core',
                "build:",
                '\t"$(BLOOD)" build --release --opt 2 --lto off hydraulics.main -o build/hydraulics',
                "build-dist:",
                '\t"$(BLOOD)" build --release --opt 3 --lto thin hydraulics.main -o build/hydraulics',
                "",
            ]
        ),
        encoding="utf-8",
    )
    (root / "scripts/run.sh").write_text(
        "#!/usr/bin/env bash\ncat <<'EOF'\nblood test --engine vm pkg/core/doc.blood\nEOF\nblood test --dev pkg/core\n",
        encoding="utf-8",
    )
    (root / "scripts/build-android-server.sh").write_text(
        "#!/usr/bin/env bash\nWRAPPER=build/android/x86_64-android-cc.sh\nBLOOD_CC=\"$WRAPPER\" blood build\n",
        encoding="utf-8",
    )
    (root / ".github/workflows/ci.yml").write_text(
        "jobs:\n  check:\n    steps:\n      - run: | # comment\n          make check\n",
        encoding="utf-8",
    )
    (root / "pkg/media_native/audio.blood").write_text(
        "pub extern service AudioSys {\n    fn ping() -> i32 = \"ping\"\n}\n",
        encoding="utf-8",
    )
    (root / "pkg/core/clean_tests.blood").write_text(
        "\n".join(
            [
                '@tag("fuzz")',
                'test "fuzz ok" (seed: u64) {',
                "    let _ = seed",
                "}",
                '@tag("slow")',
                '@tag("uncached")',
                'test "uncached stacked" {',
                "    let _ = std.perf.now_ns()",
                "}",
                '@tag("slow", "uncached")',
                'test "uncached multi" {',
                "    let _ = fork { 1 }",
                "}",
                "@tag(",
                '    "uncached"',
                ') test "multiline same line" {',
                "    let _ = std.perf.now_ns()",
                "}",
                'test "pure ok" {',
                "    // fork { AudioSys std.perf.now_ns",
                '    let s = "std.perf.now_ns AudioSys fork {"',
                '    let r = r#"fork { std.perf.now_ns ${std.perf.now_ns()} }"#',
                "    let _ = (s, r)",
                "}",
                "",
            ]
        ),
        encoding="utf-8",
    )
    (root / "blood-lint.json").write_text(
        '{"lexicon": true, "cache_keys": true, "allow": []}\n',
        encoding="utf-8",
    )
    (root / "apps/hydraulics/mirror.blood").write_text(
        "pub fn small() -> i32 {\n    1\n}\n",
        encoding="utf-8",
    )
    (root / "AGENTS.md").write_text(
        "Tiers: make fast, make smoke, make check, make pre-push, make hygiene, scripts/check-dev-hygiene.py\n",
        encoding="utf-8",
    )


def _assert_case(name: str, findings: list[Finding], expected_rule: str | None) -> tuple[bool, str]:
    rules = {f.rule for f in findings}
    if expected_rule is None:
        if findings:
            return False, f"FAIL: {name}: expected 0 findings, got {findings}"
        return True, f"PASS: {name}"
    if expected_rule not in rules:
        return False, f"FAIL: {name}: expected rule '{expected_rule}', got {sorted(rules)}"
    return True, f"PASS: {name}"


def run_self_test() -> int:
    results: list[tuple[bool, str]] = []

    def with_fixture(fn) -> None:
        # TemporaryDirectory raises if cleanup fails (never swallows rmtree errors).
        with tempfile.TemporaryDirectory(prefix="hyd-hygiene-test-") as td:
            root = pathlib.Path(td)
            _write_clean_fixture(root)
            fn(root)

    # Clean fixture (includes quoted heredoc + multiline @tag(...) test + raw ${...})
    with_fixture(lambda r: results.append(_assert_case("clean fixture", run_all_checks(r), None)))

    # 1. no-full-lto-in-dev
    def t_lto(r: pathlib.Path) -> None:
        (r / "Makefile").write_text(
            "build:\n\tblood build --release --opt 3 --lto full hydraulics.main\n",
            encoding="utf-8",
        )
        results.append(_assert_case("rule no-full-lto-in-dev", run_all_checks(r), "no-full-lto-in-dev"))

    with_fixture(t_lto)

    # 1b. target-specific BLOOD_LTO=full / BLOOD_OPT=3
    def t_lto_target_var(r: pathlib.Path) -> None:
        (r / "Makefile").write_text(
            "build: BLOOD_LTO := full\nbuild:\n\tblood build --release\n",
            encoding="utf-8",
        )
        results.append(
            _assert_case("rule no-full-lto-in-dev (target-specific var)", run_all_checks(r), "no-full-lto-in-dev")
        )

    with_fixture(t_lto_target_var)

    # 1c. define NAME...endef invoked by dev target via $(NAME)
    def t_lto_define_invoked(r: pathlib.Path) -> None:
        (r / "Makefile").write_text(
            "define DEV_BUILD\n\tblood build --release --lto full hydraulics.main\nendef\nfast:\n\t$(DEV_BUILD)\n",
            encoding="utf-8",
        )
        results.append(
            _assert_case("rule no-full-lto-in-dev (invoked define)", run_all_checks(r), "no-full-lto-in-dev")
        )

    with_fixture(t_lto_define_invoked)

    # 2a. no-ephemeral-blood-db (BLOOD_DB mktemp)
    def t_db(r: pathlib.Path) -> None:
        (r / "scripts/run.sh").write_text(
            'TMP_DIR="$(mktemp -d)"\nBLOOD_DB="$TMP_DIR/db" blood check\n',
            encoding="utf-8",
        )
        results.append(_assert_case("rule no-ephemeral-blood-db (BLOOD_DB)", run_all_checks(r), "no-ephemeral-blood-db"))

    with_fixture(t_db)

    # 2b. no-ephemeral-blood-db (build-android-server.sh BLOOD_CC mktemp wrapper)
    def t_cc_tmp(r: pathlib.Path) -> None:
        (r / "scripts/build-android-server.sh").write_text(
            'TMP_DIR="$(mktemp -d)"\nWRAPPER="${TMP_DIR}/x86_64-android-cc.sh"\nBLOOD_CC="${WRAPPER}" blood build\n',
            encoding="utf-8",
        )
        results.append(
            _assert_case("rule no-ephemeral-blood-db (BLOOD_CC mktemp)", run_all_checks(r), "no-ephemeral-blood-db")
        )

    with_fixture(t_cc_tmp)

    # 2c. no-ephemeral-blood-db (indirect in-checkout / $PWD / relative BLOOD_DB)
    def t_db_checkout(r: pathlib.Path) -> None:
        (r / "scripts/run.sh").write_text(
            'BLOOD_DB="$(pwd)/.store" blood check\n',
            encoding="utf-8",
        )
        results.append(
            _assert_case("rule no-ephemeral-blood-db ($(pwd) in-checkout)", run_all_checks(r), "no-ephemeral-blood-db")
        )

    with_fixture(t_db_checkout)

    def t_db_rel(r: pathlib.Path) -> None:
        (r / "scripts/run.sh").write_text(
            'blood --db .blood-store check\n',
            encoding="utf-8",
        )
        results.append(
            _assert_case("rule no-ephemeral-blood-db (relative --db)", run_all_checks(r), "no-ephemeral-blood-db")
        )

    with_fixture(t_db_rel)

    # 3. no-file-level-blood-test (including run_cmd wrapper unwrapping)
    def t_file_test(r: pathlib.Path) -> None:
        (r / "scripts/run.sh").write_text(
            'run_cmd "$BLOOD" test --dev pkg/core/foo.blood\n',
            encoding="utf-8",
        )
        results.append(
            _assert_case("rule no-file-level-blood-test (run_cmd wrapper)", run_all_checks(r), "no-file-level-blood-test")
        )

    with_fixture(t_file_test)

    # 4. no-vm-engine-on-sim-pkgs (including YAML folded '>' scalar + run_cmd wrapper)
    def t_vm_yaml_folded(r: pathlib.Path) -> None:
        (r / ".github/workflows/ci.yml").write_text(
            "jobs:\n  check:\n    steps:\n      - run: >-\n          blood test\n          --engine vm pkg/core\n",
            encoding="utf-8",
        )
        results.append(
            _assert_case("rule no-vm-engine-on-sim-pkgs (YAML folded >)", run_all_checks(r), "no-vm-engine-on-sim-pkgs")
        )

    with_fixture(t_vm_yaml_folded)

    # 5a. tag-uncacheable-tests (extern service)
    def t_tag_svc(r: pathlib.Path) -> None:
        (r / "pkg/core/bad_tests.blood").write_text(
            'test "uses extern" {\n    provide { AudioSys } { let _ = AudioSys.ping() }\n}\n',
            encoding="utf-8",
        )
        results.append(
            _assert_case("rule tag-uncacheable-tests (extern service)", run_all_checks(r), "tag-uncacheable-tests")
        )

    with_fixture(t_tag_svc)

    # 5b. tag-uncacheable-tests (stdlib extern service std.os.Libc)
    def t_tag_libc(r: pathlib.Path) -> None:
        (r / "pkg/core/libc_tests.blood").write_text(
            'test "uses libc" {\n    provide { std.os.Libc } { () }\n}\n',
            encoding="utf-8",
        )
        results.append(
            _assert_case("rule tag-uncacheable-tests (std.os.Libc)", run_all_checks(r), "tag-uncacheable-tests")
        )

    with_fixture(t_tag_libc)

    # 5c. tag-uncacheable-tests (intra-package transitive helper call-graph closure)
    def t_tag_helper_closure(r: pathlib.Path) -> None:
        (r / "pkg/core/helpers.blood").write_text(
            "priv fn leaf_fork() { let _ = fork { 1 } }\n"
            "priv fn mid_helper() { leaf_fork() }\n"
            'test "calls transitive helper" {\n    mid_helper()\n}\n',
            encoding="utf-8",
        )
        results.append(
            _assert_case("rule tag-uncacheable-tests (helper closure)", run_all_checks(r), "tag-uncacheable-tests")
        )

    with_fixture(t_tag_helper_closure)

    # 5d. tag-uncacheable-tests (executable ${...} string interpolation preserved!)
    def t_tag_interp(r: pathlib.Path) -> None:
        (r / "pkg/core/interp_tests.blood").write_text(
            'test "interp now" {\n    let s = "t=${std.perf.now_ns()}"\n    let _ = s\n}\n',
            encoding="utf-8",
        )
        results.append(
            _assert_case("rule tag-uncacheable-tests (${...} interpolation)", run_all_checks(r), "tag-uncacheable-tests")
        )

    with_fixture(t_tag_interp)

    # 5e. tag-uncacheable-tests (non-test inline @tag must NOT leak into next test!)
    def t_tag_no_leak(r: pathlib.Path) -> None:
        (r / "pkg/core/noleak_tests.blood").write_text(
            '@tag("uncached") priv fn unrelated() {}\n'
            'test "untagged fork" {\n    let _ = fork { 1 }\n}\n',
            encoding="utf-8",
        )
        results.append(
            _assert_case("rule tag-uncacheable-tests (non-test attr no leak)", run_all_checks(r), "tag-uncacheable-tests")
        )

    with_fixture(t_tag_no_leak)

    # 6a. no-lint-allowlist-regressions (non-empty allow)
    def t_lint(r: pathlib.Path) -> None:
        (r / "blood-lint.json").write_text('{"allow": ["unused_var"]}\n', encoding="utf-8")
        results.append(
            _assert_case("rule no-lint-allowlist-regressions", run_all_checks(r), "no-lint-allowlist-regressions")
        )

    with_fixture(t_lint)

    # 6b. no-lint-allowlist-regressions (duplicate JSON key rejected!)
    def t_lint_dup(r: pathlib.Path) -> None:
        (r / "blood-lint.json").write_text('{"allow": ["bad"], "allow": []}\n', encoding="utf-8")
        results.append(
            _assert_case(
                "rule no-lint-allowlist-regressions (duplicate key)", run_all_checks(r), "no-lint-allowlist-regressions"
            )
        )

    with_fixture(t_lint_dup)

    # 6c. no-lint-allowlist-regressions (NaN / Infinity rejected!)
    def t_lint_nan(r: pathlib.Path) -> None:
        (r / "blood-lint.json").write_text('{"allow": [], "bad": NaN}\n', encoding="utf-8")
        results.append(
            _assert_case("rule no-lint-allowlist-regressions (NaN)", run_all_checks(r), "no-lint-allowlist-regressions")
        )

    with_fixture(t_lint_nan)

    # 7. no-monolithic-mirror-regression
    def t_mirror(r: pathlib.Path) -> None:
        body = "\n".join(f"    let v{i} = {i}" for i in range(499))
        (r / "apps/hydraulics/mirror.blood").write_text(
            f"pub fn huge() -> i32 {{\n{body}\n    0\n}}\n",
            encoding="utf-8",
        )
        results.append(
            _assert_case(
                "rule no-monolithic-mirror-regression (502 lines)", run_all_checks(r), "no-monolithic-mirror-regression"
            )
        )

    with_fixture(t_mirror)

    # 8. agents-docs-sync (whole-token boundary: 'make faster' does NOT satisfy 'make fast')
    def t_agents(r: pathlib.Path) -> None:
        (r / "AGENTS.md").write_text(
            "Tiers: make faster, make smoke, make check, make pre-push, make hygiene, scripts/check-dev-hygiene.py\n",
            encoding="utf-8",
        )
        results.append(_assert_case("rule agents-docs-sync (whole-token)", run_all_checks(r), "agents-docs-sync"))

    with_fixture(t_agents)

    # Edge case 1: Makefile define...endef with unmatched quotes before violating recipe
    def t_edge_define(r: pathlib.Path) -> None:
        (r / "Makefile").write_text(
            "\n".join(
                [
                    "define EMBED_PY",
                    "msg = \"don't close this quote",
                    "other = 'unmatched",
                    "endef",
                    "fast:",
                    "\tblood build --release --lto full hydraulics.main",
                    "",
                ]
            ),
            encoding="utf-8",
        )
        findings = run_all_checks(r)
        hits = [f for f in findings if f.rule == "no-full-lto-in-dev" and f.line == 6]
        if hits:
            results.append((True, "PASS: edge 1 define...endef unmatched quotes"))
        else:
            results.append((False, f"FAIL: edge 1 define...endef unmatched quotes: got {findings}"))

    with_fixture(t_edge_define)

    # Edge case 2: Quoted "$(BLOOD)" --self-profile --db /x test pkg/core/foo.blood with @ and \ continuation
    def t_edge_quoted_cont(r: pathlib.Path) -> None:
        (r / "Makefile").write_text(
            "\n".join(
                [
                    "fast:",
                    '\t@"$(BLOOD)" --self-profile \\',
                    "\t\t--db /x test pkg/core/foo.blood",
                    "",
                ]
            ),
            encoding="utf-8",
        )
        findings = run_all_checks(r)
        hits = [f for f in findings if f.rule == "no-file-level-blood-test" and f.line == 2]
        if hits:
            results.append((True, "PASS: edge 2 quoted BLOOD + @ + continuation + accurate line"))
        else:
            results.append((False, f"FAIL: edge 2 quoted BLOOD + @ + continuation: got {findings}"))

    with_fixture(t_edge_quoted_cont)

    # Edge case 3: // fork { comment and "std.perf.now_ns" literal produce 0 false positives
    def t_edge_comments_literals(r: pathlib.Path) -> None:
        (r / "pkg/core/clean_extra_tests.blood").write_text(
            "\n".join(
                [
                    'test "comment and literal only" {',
                    "    // fork { AudioSys std.perf.now_ns()",
                    '    let a = "std.perf.now_ns"',
                    '    let b = "fork {"',
                    '    let c = """std.perf.now_ns AudioSys fork {"""',
                    "    let _ = (a, b, c)",
                    "}",
                    "",
                ]
            ),
            encoding="utf-8",
        )
        results.append(_assert_case("edge 3 comment/literal zero false positives", run_all_checks(r), None))

    with_fixture(t_edge_comments_literals)

    # Edge case 4: Non-*_tests.blood file with untagged (seed: u64) test
    def t_edge_non_tests_file(r: pathlib.Path) -> None:
        (r / "pkg/core/inline_fuzz.blood").write_text(
            'test "inline fuzz" (seed: u64) {\n    let _ = seed\n}\n',
            encoding="utf-8",
        )
        findings = run_all_checks(r)
        hits = [f for f in findings if f.rule == "tag-uncacheable-tests" and f.path.endswith("inline_fuzz.blood")]
        if hits:
            results.append((True, "PASS: edge 4 non-*_tests.blood inline fuzz caught"))
        else:
            results.append((False, f"FAIL: edge 4 non-*_tests.blood inline fuzz: got {findings}"))

    with_fixture(t_edge_non_tests_file)

    # Edge case 5: apps/hydraulics/mirror_extra.blood with a 501-line function
    def t_edge_mirror_extra(r: pathlib.Path) -> None:
        body = "\n".join(f"    let x{i} = {i}" for i in range(498))
        (r / "apps/hydraulics/mirror_extra.blood").write_text(
            f"pub fn extra() -> i32 {{\n{body}\n    0\n}}\n",
            encoding="utf-8",
        )
        findings = run_all_checks(r)
        hits = [
            f
            for f in findings
            if f.rule == "no-monolithic-mirror-regression"
            and f.path.endswith("mirror_extra.blood")
            and "501 lines" in f.message
        ]
        if hits:
            results.append((True, "PASS: edge 5 mirror_extra.blood 501-line fn caught"))
        else:
            results.append((False, f"FAIL: edge 5 mirror_extra.blood 501-line fn: got {findings}"))

    with_fixture(t_edge_mirror_extra)

    # Edge case 6: Global Makefile defaults (BLOOD_LTO ?= full + export BLOOD_DB)
    def t_edge_make_global_vars(r: pathlib.Path) -> None:
        (r / "Makefile").write_text(
            "BLOOD_LTO ?= full\nexport BLOOD_DB := $(CURDIR)/.db\nfast:\n\tblood check\n",
            encoding="utf-8",
        )
        findings = run_all_checks(r)
        rules = {f.rule for f in findings}
        if {"no-full-lto-in-dev", "no-ephemeral-blood-db"}.issubset(rules):
            results.append((True, "PASS: edge 6 global Make defaults (BLOOD_LTO ?= full + export BLOOD_DB)"))
        else:
            results.append((False, f"FAIL: edge 6 global Make defaults: got {findings}"))

    with_fixture(t_edge_make_global_vars)

    # Edge case 7: Conditional shell invocation (if run_cmd ...)
    def t_edge_if_run_cmd(r: pathlib.Path) -> None:
        (r / "scripts/run.sh").write_text(
            'if run_cmd "$BLOOD" test --dev pkg/core/foo.blood; then\n    echo ok\nfi\n',
            encoding="utf-8",
        )
        results.append(
            _assert_case("edge 7 conditional if run_cmd caught", run_all_checks(r), "no-file-level-blood-test")
        )

    with_fixture(t_edge_if_run_cmd)

    # Edge case 8: GitHub workflow env: overrides (BLOOD_TEST_VM: "1" and BLOOD_LTO: full)
    def t_edge_wf_env(r: pathlib.Path) -> None:
        (r / ".github/workflows/ci.yml").write_text(
            'jobs:\n  check:\n    env:\n      BLOOD_TEST_VM: "1"\n      BLOOD_LTO: full\n    steps:\n      - run: make check\n',
            encoding="utf-8",
        )
        findings = run_all_checks(r)
        rules = {f.rule for f in findings}
        if {"no-vm-engine-on-sim-pkgs", "no-full-lto-in-dev"}.issubset(rules):
            results.append((True, "PASS: edge 8 workflow env overrides (BLOOD_TEST_VM + BLOOD_LTO)"))
        else:
            results.append((False, f"FAIL: edge 8 workflow env overrides: got {findings}"))

    with_fixture(t_edge_wf_env)

    # Edge case 9: Commented-out tags (// @tag("uncached") and multiline // "uncached")
    def t_edge_commented_tags(r: pathlib.Path) -> None:
        (r / "pkg/core/commented_tag_tests.blood").write_text(
            "\n".join(
                [
                    '// @tag("uncached")',
                    'test "line commented tag" {',
                    "    let _ = fork { 1 }",
                    "}",
                    "@tag(",
                    '    // "uncached"',
                    '    "slow"',
                    ")",
                    'test "multiline commented tag" {',
                    "    let _ = std.perf.now_ns()",
                    "}",
                    "",
                ]
            ),
            encoding="utf-8",
        )
        findings = [
            f
            for f in run_all_checks(r)
            if f.rule == "tag-uncacheable-tests" and f.path.endswith("commented_tag_tests.blood")
        ]
        if len(findings) == 2:
            results.append((True, "PASS: edge 9 commented-out tags do not satisfy @tag(\"uncached\")"))
        else:
            results.append((False, f"FAIL: edge 9 commented-out tags: expected 2 findings, got {findings}"))

    with_fixture(t_edge_commented_tags)

    # Edge case 10: Indented 501-line mirror function caught
    def t_edge_indented_mirror(r: pathlib.Path) -> None:
        body = "\n".join(f"        let x{i} = {i}" for i in range(498))
        (r / "apps/hydraulics/mirror_indented.blood").write_text(
            f"    pub fn indented_huge() -> i32 {{\n{body}\n        0\n    }}\n",
            encoding="utf-8",
        )
        findings = run_all_checks(r)
        hits = [
            f
            for f in findings
            if f.rule == "no-monolithic-mirror-regression"
            and f.path.endswith("mirror_indented.blood")
            and "501 lines" in f.message
        ]
        if hits:
            results.append((True, "PASS: edge 10 indented 501-line mirror fn caught"))
        else:
            results.append((False, f"FAIL: edge 10 indented 501-line mirror fn: got {findings}"))

    with_fixture(t_edge_indented_mirror)

    # Edge case 11: Attributed helper (@inline priv fn) propagates transitive uncacheability
    def t_edge_attr_helper(r: pathlib.Path) -> None:
        (r / "pkg/core/attr_helper_tests.blood").write_text(
            '@inline priv fn timing_helper() -> u64 {\n    std.perf.now_ns()\n}\n'
            'test "calls attributed helper" {\n    let _ = timing_helper()\n}\n',
            encoding="utf-8",
        )
        results.append(
            _assert_case("edge 11 attributed helper propagates uncacheability", run_all_checks(r), "tag-uncacheable-tests")
        )

    with_fixture(t_edge_attr_helper)

    # Edge case 12: Chained shell wrappers defined in reverse order
    def t_edge_chained_wrappers(r: pathlib.Path) -> None:
        (r / "scripts/run.sh").write_text(
            'outer() {\n    inner "$@"\n}\ninner() {\n    "$BLOOD" "$@"\n}\nouter test --dev pkg/core/foo.blood\n',
            encoding="utf-8",
        )
        results.append(
            _assert_case(
                "edge 12 reverse-ordered chained shell wrappers", run_all_checks(r), "no-file-level-blood-test"
            )
        )

    with_fixture(t_edge_chained_wrappers)

    # Edge case 13: $(call BAD,full) expands numeric $(1) param inside define...endef
    def t_edge_call_numeric_param(r: pathlib.Path) -> None:
        (r / "Makefile").write_text(
            "define BAD\n\tblood build --release --lto $(1) hydraulics.main\nendef\nfast:\n\t$(call BAD,full)\n",
            encoding="utf-8",
        )
        results.append(
            _assert_case("edge 13 $(call BAD,full) expands $(1)", run_all_checks(r), "no-full-lto-in-dev")
        )

    with_fixture(t_edge_call_numeric_param)

    # Edge case 14: YAML '>' folded scalar comment semantics (same indent folds vs extra indent breaks)
    def t_edge_yaml_folded_comment(r: pathlib.Path) -> None:
        (r / ".github/workflows/ci.yml").write_text(
            "jobs:\n  check:\n    steps:\n      - run: >-\n          # disabled\n          blood test --engine vm pkg/core\n",
            encoding="utf-8",
        )
        ok_folded = len(run_all_checks(r)) == 0
        (r / ".github/workflows/ci.yml").write_text(
            "jobs:\n  check:\n    steps:\n      - run: >-\n          # disabled\n            blood test --engine vm pkg/core\n",
            encoding="utf-8",
        )
        hits_indented = [f for f in run_all_checks(r) if f.rule == "no-vm-engine-on-sim-pkgs"]
        if ok_folded and hits_indented:
            results.append((True, "PASS: edge 14 YAML '>' folded comment vs more-indented command"))
        else:
            results.append(
                (False, f"FAIL: edge 14 YAML '>' folded comment: ok_folded={ok_folded} hits_indented={hits_indented}")
            )

    with_fixture(t_edge_yaml_folded_comment)

    # Edge case 15: Inline & multiline YAML flow mapping env: { BLOOD_DB: ..., BLOOD_LTO: full, BLOOD_TEST_VM: "1" }
    def t_edge_yaml_flow_env(r: pathlib.Path) -> None:
        (r / ".github/workflows/ci.yml").write_text(
            'jobs:\n  check:\n    env: {\n      BLOOD_DB: /tmp/blood-db-ci,\n      BLOOD_LTO: full,\n      BLOOD_TEST_VM: "1"\n    }\n    steps:\n      - run: make check\n',
            encoding="utf-8",
        )
        rules = {f.rule for f in run_all_checks(r)}
        expected = {"no-ephemeral-blood-db", "no-full-lto-in-dev", "no-vm-engine-on-sim-pkgs"}
        if expected.issubset(rules):
            results.append((True, "PASS: edge 15 multiline YAML flow mapping env: catches DB+LTO+VM"))
        else:
            results.append((False, f"FAIL: edge 15 multiline YAML flow mapping env: got {sorted(rules)}"))

    with_fixture(t_edge_yaml_flow_env)

    # Edge case 16: Quoted YAML env value followed by inline comment (`BLOOD_TEST_VM: "1" # enable VM`)
    def t_edge_yaml_quoted_inline_comment(r: pathlib.Path) -> None:
        (r / ".github/workflows/ci.yml").write_text(
            'jobs:\n  check:\n    env:\n      BLOOD_TEST_VM: "1" # enable VM\n    steps:\n      - run: make check\n',
            encoding="utf-8",
        )
        results.append(
            _assert_case(
                'edge 16 YAML quoted env value with inline comment (BLOOD_TEST_VM: "1" # comment)',
                run_all_checks(r),
                "no-vm-engine-on-sim-pkgs",
            )
        )

    with_fixture(t_edge_yaml_quoted_inline_comment)

    # Edge case 17: Multiline YAML flow mapping with quoted '}' before BLOOD_LTO: full
    def t_edge_yaml_flow_quoted_brace(r: pathlib.Path) -> None:
        (r / ".github/workflows/ci.yml").write_text(
            'jobs:\n  check:\n    env: {\n      FOO: "a}",\n      BAR: \'b}\', # comment }\n      BLOOD_LTO: full\n    }\n    steps:\n      - run: make check\n',
            encoding="utf-8",
        )
        results.append(
            _assert_case(
                "edge 17 multiline YAML flow mapping with quoted '}' catches BLOOD_LTO: full",
                run_all_checks(r),
                "no-full-lto-in-dev",
            )
        )

    with_fixture(t_edge_yaml_flow_quoted_brace)

    # Edge case 18: Workspace file-size ratchet (new >750L and owed growth caught; owed <= ceiling passes)
    def t_edge_file_size_ratchet(r: pathlib.Path) -> None:
        (r / "scripts/file-size-owed.json").write_text(
            '{"pkg/core/big_ok.blood": 760, "pkg/core/big_grew.blood": 760}\n',
            encoding="utf-8",
        )
        (r / "pkg/core/big_ok.blood").write_text("// line\n" * 760, encoding="utf-8")
        (r / "pkg/core/big_grew.blood").write_text("// line\n" * 761, encoding="utf-8")
        (r / "pkg/core/new_big.blood").write_text("// line\n" * 751, encoding="utf-8")
        findings = [f for f in run_all_checks(r) if f.rule == "no-monolithic-mirror-regression"]
        got = sorted(f.path for f in findings)
        if got == ["pkg/core/big_grew.blood", "pkg/core/new_big.blood"]:
            results.append((True, "PASS: edge 18 workspace file-size ratchet"))
        else:
            results.append((False, f"FAIL: edge 18 workspace file-size ratchet: got {got}"))

    with_fixture(t_edge_file_size_ratchet)

    passed = sum(1 for ok, _ in results if ok)
    for _, msg in results:
        print(msg)
    print(f"PASS: {passed}/{len(results)} self-tests")
    return 0 if passed == len(results) else 1


def main() -> int:
    parser = argparse.ArgumentParser(description="Hydraulics static dev-loop hygiene gate")
    parser.add_argument("--root", type=pathlib.Path, default=None, help="Repository root to check")
    parser.add_argument("--self-test", action="store_true", help="Run built-in rule and parser self-tests")
    args = parser.parse_args()

    if args.self_test:
        return run_self_test()

    root = (args.root or pathlib.Path(__file__).resolve().parent.parent).resolve()
    t0 = time.perf_counter()
    findings = run_all_checks(root)
    elapsed_ms = (time.perf_counter() - t0) * 1000.0
    if findings:
        for f in findings:
            print(f"[check-dev-hygiene] FAIL {f.rule} {f.path}:{f.line}: {f.message}", file=sys.stderr)
        print(f"[check-dev-hygiene] {len(findings)} finding(s) ({elapsed_ms:.1f} ms)", file=sys.stderr)
        return 1
    print(f"[check-dev-hygiene] OK (8 rules checked, {elapsed_ms:.1f} ms)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
