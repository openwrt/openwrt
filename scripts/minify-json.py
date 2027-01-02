#!/usr/bin/env python3
import base64
import hashlib
import json
import os
import stat
import sys
import tempfile

SCHEMA_META_KEYS = {"$schema", "$id", "title", "description", "$comment"}
SCHEMA_MAP_KEYS = {"properties", "patternProperties", "definitions", "$defs"}
SCHEMA_SUB_KEYS = {"items", "additionalItems", "additionalProperties", "contains", "propertyNames", "if", "then", "else", "not"}
SCHEMA_LIST_KEYS = {"allOf", "anyOf", "oneOf"}

def strip_schema_node(node):
    if not isinstance(node, dict):
        return node
    out = {}
    for k, v in node.items():
        if k in SCHEMA_META_KEYS:
            continue
        if k in SCHEMA_MAP_KEYS and isinstance(v, dict):
            out[k] = {prop: strip_schema_node(sub) for prop, sub in v.items()}
        elif k in SCHEMA_SUB_KEYS and isinstance(v, dict):
            out[k] = strip_schema_node(v)
        elif k in SCHEMA_LIST_KEYS and isinstance(v, list):
            out[k] = [strip_schema_node(sub) for sub in v]
        else:
            out[k] = v
    return out

def write_atomic(path, text):
    dirpath = os.path.dirname(path)
    st = os.stat(path)
    fd, tmp_path = tempfile.mkstemp(prefix=".minify-", suffix=".tmp", dir=dirpath)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as f:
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

    try:
        entries = sorted(os.listdir(info_dir))
    except OSError as exc:
        sys.exit(f"minify-json: failed to read {info_dir}: {exc}")

    for entry in entries:
        if not entry.endswith(".files-sha256sum"):
            continue
        sum_path = os.path.join(info_dir, entry)
        if os.path.islink(sum_path) or not os.path.isfile(sum_path):
            continue

        try:
            with open(sum_path, "r", encoding="utf-8") as f:
                lines = f.readlines()
        except OSError as exc:
            sys.exit(f"minify-json: failed to read {sum_path}: {exc}")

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
            try:
                write_atomic(sum_path, "".join(new_lines))
            except OSError as exc:
                sys.exit(f"minify-json: failed to write {sum_path}: {exc}")

def format_apk_digest(old_z_value, content_bytes):
    if old_z_value.startswith("Q2"):
        digest = hashlib.sha256(content_bytes).digest()
        return "Q2" + base64.b64encode(digest).decode("ascii")
    if old_z_value.startswith("Q1"):
        digest = hashlib.sha1(content_bytes).digest()
        return "Q1" + base64.b64encode(digest).decode("ascii")
    return None

def refresh_apk_checksums(rootfs, updated_files):
    db_path = os.path.join(rootfs, "lib", "apk", "db", "installed")
    if os.path.islink(db_path) or not os.path.isfile(db_path):
        return

    try:
        with open(db_path, "r", encoding="utf-8") as f:
            lines = f.readlines()
    except OSError as exc:
        sys.exit(f"minify-json: failed to read {db_path}: {exc}")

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
        try:
            write_atomic(db_path, "".join(new_lines))
        except OSError as exc:
            sys.exit(f"minify-json: failed to write {db_path}: {exc}")

def main():
    if len(sys.argv) != 2:
        sys.exit(f"Usage: {sys.argv[0]} <rootfs-dir>")

    rootfs = os.path.abspath(sys.argv[1])
    schema_dir = os.path.join(rootfs, "usr", "share", "schema")
    updated_files = {}

    for dirpath, _, filenames in os.walk(rootfs):
        in_schema = dirpath == schema_dir or dirpath.startswith(schema_dir + os.sep)
        for name in filenames:
            if not name.endswith(".json"):
                continue
            path = os.path.join(dirpath, name)
            if os.path.islink(path):
                continue
            try:
                with open(path, "r", encoding="utf-8") as f:
                    original_text = f.read()
                data = json.loads(original_text)
            except (OSError, ValueError) as exc:
                sys.stderr.write(f"minify-json: skipping invalid JSON {path}: {exc}\n")
                continue

            if in_schema:
                data = strip_schema_node(data)

            try:
                compact = json.dumps(data, separators=(",", ":"), ensure_ascii=False)
                if compact != original_text:
                    write_atomic(path, compact)
                    rel_path = "/" + os.path.relpath(path, rootfs).replace(os.sep, "/")
                    updated_files[rel_path] = compact.encode("utf-8")
            except (OSError, ValueError) as exc:
                sys.exit(f"minify-json: failed to write {path}: {exc}")

    if updated_files:
        refresh_apk_checksums(rootfs, updated_files)
        refresh_ipk_checksums(rootfs, updated_files)

if __name__ == "__main__":
    main()
