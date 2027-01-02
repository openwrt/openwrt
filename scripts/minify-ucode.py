#!/usr/bin/env python3
import base64
import hashlib
import os
import shlex
import stat
import sys
import tempfile

KEYWORDS = {
    "return", "typeof", "delete", "in", "of", "case", "throw",
    "else", "do", "yield", "await", "export", "default"
}


def classify_shebang(head):
    if not head.startswith("#!"): return "code"
    try: t = shlex.split(head[2:].strip())
    except ValueError: return None
    if not t: return None
    i = 1 if (t[0].endswith("/env") or t[0]=="env") else 0
    while i < len(t) and t[i].startswith("-"): i += 1
    if i >= len(t): return None
    prog = t[i].rsplit("/", 1)[-1]
    if prog == "utpl": return "template"
    if prog == "ucode":
        for a in t[i+1:]:
            if a == "--": break
            if a.startswith("-") and not a.startswith("--") and "T" in a[1:]: return "template"
        return "code"
    return None


def strip_uc_code(src, start=0, stop_tags=()):
    out = []
    i, n = start, len(src)
    prev = "START"
    brace_depth = 0
    track_braces = "}" in stop_tags
    utpl_close = tuple(t for t in stop_tags if t != "}")

    while i < n:
        if track_braces and src[i] == "{":
            brace_depth += 1
            out.append("{")
            prev = "PUNCT"
            i += 1
            continue

        if track_braces and src[i] == "}" and brace_depth > 0:
            brace_depth -= 1
            out.append("}")
            prev = "PUNCT"
            i += 1
            continue

        for tag in stop_tags:
            if src.startswith(tag, i):
                return "".join(out), i
        ch = src[i]

        if ch in " \t\r\n":
            out.append(ch)
            i += 1
            continue

        if ch == "/" and i + 1 < n:
            nxt_ch = src[i + 1]
            if nxt_ch == "/":
                i += 2
                while i < n and src[i] != "\n":
                    if utpl_close and any(src.startswith(tag, i) for tag in utpl_close):
                        break
                    i += 1
                continue
            if nxt_ch == "*":
                end = src.find("*/", i + 2)
                end = n if end == -1 else end + 2
                out.append(" " + "\n" * src[i:end].count("\n"))
                i = end
                continue

        if ch in ("'", '"'):
            q = ch
            j = i + 1
            while j < n:
                if src[j] == "\\":
                    j += 2
                elif src[j] == q:
                    j += 1
                    break
                else:
                    j += 1
            out.append(src[i:j])
            i = j
            prev = "VAL"
            continue

        if ch == "`":
            out.append("`")
            i += 1
            while i < n:
                if src[i] == "\\":
                    out.append(src[i:i + 2])
                    i += 2
                elif src[i] == "`":
                    out.append("`")
                    i += 1
                    break
                elif src[i] == "$" and i + 1 < n and src[i + 1] == "{":
                    out.append("${")
                    sub, nxt = strip_uc_code(src, i + 2, ("}",))
                    out.append(sub)
                    if nxt < n and src[nxt] == "}":
                        out.append("}")
                        i = nxt + 1
                    else:
                        i = nxt
                else:
                    out.append(src[i])
                    i += 1
            prev = "VAL"
            continue

        if ch == "/" and prev in ("START", "OP"):
            j = i + 1
            in_class = False
            while j < n:
                c = src[j]
                if c == "\\":
                    j += 2
                elif c == "[":
                    in_class = True
                    j += 1
                elif c == "]" and in_class:
                    in_class = False
                    j += 1
                elif c == "/" and not in_class:
                    j += 1
                    while j < n and src[j].isalpha():
                        j += 1
                    break
                elif c == "\n":
                    break
                else:
                    j += 1
            out.append(src[i:j])
            i = j
            prev = "VAL"
            continue

        if ch.isalpha() or ch == "_":
            j = i + 1
            while j < n and (src[j].isalnum() or src[j] == "_"):
                j += 1
            word = src[i:j]
            out.append(word)
            prev = "OP" if (word in KEYWORDS and prev != "DOT") else "VAL"
            i = j
            continue

        if ch.isdigit():
            j = i + 1
            while j < n and (src[j].isalnum() or src[j] in "._"):
                j += 1
            out.append(src[i:j])
            prev = "VAL"
            i = j
            continue

        if ch in ("+", "-") and i + 1 < n and src[i + 1] == ch and prev == "VAL":
            out.append(src[i:i + 2])
            prev = "VAL"
            i += 2
            continue

        if src.startswith("...", i):
            out.append("...")
            prev = "OP"
            i += 3
            continue

        out.append(ch)
        if ch in ")]}":
            prev = "VAL"
        elif ch == ".":
            prev = "DOT"
        else:
            prev = "OP"
        i += 1

    return "".join(out), i


def strip_uc_file(src, is_template=False):
    if src.startswith("#!"):
        nl = src.find("\n")
        if nl == -1:
            return src
        head, body = src[:nl + 1], src[nl + 1:]
        mode = classify_shebang(head)
        if mode is None:
            return src
        is_template = is_template or (mode == "template")
    else:
        head, body = "", src

    if is_template:
        out, i, n = [head], 0, len(body)
        while i < n:
            tags = [(body.find(t, i), t) for t in ("{%", "{{", "{#")]
            tags = [(pos, t) for pos, t in tags if pos != -1]
            if not tags:
                out.append(body[i:])
                break
            nxt, tag = min(tags, key=lambda x: x[0])
            out.append(body[i:nxt])
            if tag == "{#":
                end = body.find("#}", nxt + 2)
                end = n if end == -1 else end + 2
                lead = "{#-" if body.startswith("{#-", nxt) else "{#"
                trail = "-#}" if body[end - 3:end] == "-#}" else "#}"
                out.append(lead + "\n" * body[nxt:end].count("\n") + trail)
                i = end
            else:
                out.append(tag)
                closes = ("-%}", "%}") if tag == "{%" else ("-}}", "}}")
                sub, end = strip_uc_code(body, nxt + 2, closes)
                out.append(sub)
                close = next((c for c in closes if body.startswith(c, end)), "")
                out.append(close)
                i = end + len(close)
        return "".join(out)

    res, _ = strip_uc_code(body)
    return head + res


def write_atomic(path, text):
    dirpath = os.path.dirname(path)
    st = os.stat(path)
    fd, tmp_path = tempfile.mkstemp(prefix=".minify-", suffix=".tmp", dir=dirpath)
    try:
        with os.fdopen(fd, "w", encoding="utf-8", errors="surrogateescape") as f:
            f.write(text)
        os.chmod(tmp_path, stat.S_IMODE(st.st_mode))
        os.replace(tmp_path, path)
    except Exception:
        try:
            os.unlink(tmp_path)
        except OSError:
            pass
        raise


def refresh_ipk_checksums(rootfs, updated_files):
    info_dir = os.path.join(rootfs, "usr", "lib", "opkg", "info")
    if os.path.islink(info_dir) or not os.path.isdir(info_dir):
        return

    hex_hashes = {
        path: hashlib.sha256(content).hexdigest()
        for path, content in updated_files.items()
    }

    for entry in sorted(os.listdir(info_dir)):
        if not entry.endswith(".files-sha256sum"):
            continue
        sum_path = os.path.join(info_dir, entry)
        if os.path.islink(sum_path) or not os.path.isfile(sum_path):
            continue
        with open(sum_path, "r", encoding="utf-8") as f:
            lines = f.readlines()

        new_lines = []
        changed = False
        for line in lines:
            parts = line.rstrip("\r\n").split(None, 1)
            if len(parts) == 2 and len(parts[0]) == 64:
                old_digest, raw_path = parts
                sep_and_path = line[len(old_digest):]
                clean_path = raw_path[1:] if raw_path.startswith("*") else raw_path
                new_digest = hex_hashes.get(clean_path)
                if new_digest and new_digest != old_digest:
                    line = f"{new_digest}{sep_and_path}"
                    changed = True
            new_lines.append(line)

        if changed:
            write_atomic(sum_path, "".join(new_lines))


def format_apk_digest(old_z_value, content_bytes):
    if old_z_value.startswith("Q2"):
        return "Q2" + base64.b64encode(hashlib.sha256(content_bytes).digest()).decode("ascii")
    if old_z_value.startswith("Q1"):
        return "Q1" + base64.b64encode(hashlib.sha1(content_bytes).digest()).decode("ascii")
    return None


def refresh_apk_checksums(rootfs, updated_files):
    db_path = os.path.join(rootfs, "lib", "apk", "db", "installed")
    if os.path.islink(db_path) or not os.path.isfile(db_path):
        return

    with open(db_path, "r", encoding="utf-8") as f:
        lines = f.readlines()

    current_dir = ""
    current_file = None
    new_lines = []
    changed = False

    for line in lines:
        stripped = line.rstrip("\r\n")
        eol = line[len(stripped):]
        if not stripped:
            current_dir = ""
            current_file = None
        elif stripped.startswith("F:"):
            current_dir = stripped[2:].strip("/")
            current_file = None
        elif stripped.startswith("R:"):
            filename = stripped[2:]
            current_file = f"/{current_dir}/{filename}" if current_dir else f"/{filename}"
        elif stripped.startswith("Z:") and current_file in updated_files:
            old_z = stripped[2:]
            new_z = format_apk_digest(old_z, updated_files[current_file])
            if new_z and new_z != old_z:
                line = f"Z:{new_z}{eol}"
                changed = True
            current_file = None
        new_lines.append(line)

    if changed:
        write_atomic(db_path, "".join(new_lines))


def main():
    if len(sys.argv) != 2:
        sys.exit(f"Usage: {sys.argv[0]} <rootfs-dir>")

    rootfs = os.path.abspath(sys.argv[1])
    updated_files = {}

    for dirpath, _, filenames in os.walk(rootfs):
        for name in filenames:
            if not name.endswith((".uc", ".ut")):
                continue
            path = os.path.join(dirpath, name)
            if os.path.islink(path):
                continue
            try:
                with open(path, "r", encoding="utf-8", errors="surrogateescape") as f:
                    original_text = f.read()
                compact = strip_uc_file(original_text, is_template=name.endswith(".ut"))
                if compact != original_text:
                    write_atomic(path, compact)
                    rel_path = "/" + os.path.relpath(path, rootfs).replace(os.sep, "/")
                    updated_files[rel_path] = compact.encode("utf-8", errors="surrogateescape")
            except OSError as exc:
                sys.exit(f"minify-ucode: failed to process {path}: {exc}")

    if updated_files:
        refresh_apk_checksums(rootfs, updated_files)
        refresh_ipk_checksums(rootfs, updated_files)

if __name__ == "__main__":
    main()
