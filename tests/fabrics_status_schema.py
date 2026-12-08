#!/usr/bin/env python3
"""Validate mhvtl-fabrics status output against fabrics-status.schema.json.

Usage: fabrics_status_schema.py SCHEMA FILE...

Each FILE holds status output, one JSON object per line. Uses the
jsonschema module when it is installed; otherwise the subset of JSON Schema
2020-12 the schema uses: type, const, enum, properties, required,
additionalProperties, items, minimum, oneOf and local $ref.
"""

import json
import sys

TYPES = {
    "object": lambda v: isinstance(v, dict),
    "array": lambda v: isinstance(v, list),
    "string": lambda v: isinstance(v, str),
    "integer": lambda v: isinstance(v, int) and not isinstance(v, bool),
    "boolean": lambda v: isinstance(v, bool),
    "null": lambda v: v is None,
}


def resolve(root, ref):
    if not ref.startswith("#/"):
        raise ValueError("only local $ref: " + ref)
    node = root
    for part in ref[2:].split("/"):
        node = node[part]
    return node


def errors(root, schema, value, path):
    """The validation errors of value as a list of strings."""
    if "$ref" in schema:
        found = errors(root, resolve(root, schema["$ref"]), value, path)
        if found:
            return found
    if "type" in schema:
        types = schema["type"] if isinstance(schema["type"], list) else [schema["type"]]
        if not any(TYPES[t](value) for t in types):
            return ["%s: %r is not %s" % (path, value, "/".join(types))]
    if "const" in schema and value != schema["const"]:
        return ["%s: %r is not %r" % (path, value, schema["const"])]
    if "enum" in schema and value not in schema["enum"]:
        return ["%s: %r is not one of %r" % (path, value, schema["enum"])]
    if "minimum" in schema and TYPES["integer"](value) and value < schema["minimum"]:
        return ["%s: %r is below %r" % (path, value, schema["minimum"])]
    if "oneOf" in schema:
        found = [errors(root, s, value, path) for s in schema["oneOf"]]
        matched = sum(not f for f in found)
        if matched == 0:
            # The errors against the closest alternative
            return min(found, key=len)
        if matched > 1:
            return ["%s: matches %d of the oneOf schemas" % (path, matched)]
    found = []
    if isinstance(value, dict):
        props = schema.get("properties", {})
        for key in schema.get("required", []):
            if key not in value:
                found.append("%s: %s missing" % (path, key))
        for key, item in value.items():
            if key in props:
                found += errors(root, props[key], item, path + "." + key)
            elif schema.get("additionalProperties") is False:
                found.append("%s: unexpected %s" % (path, key))
    if isinstance(value, list) and "items" in schema:
        for i, item in enumerate(value):
            found += errors(root, schema["items"], item, "%s[%d]" % (path, i))
    return found


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    with open(sys.argv[1]) as f:
        schema = json.load(f)
    try:
        import jsonschema
        validator = jsonschema.Draft202012Validator(schema)
    except ImportError:
        validator = None
    failed = 0
    for name in sys.argv[2:]:
        with open(name) as f:
            lines = [l for l in f.read().splitlines() if l]
        if not lines:
            print("FAIL %s: no status" % name)
            failed += 1
        for n, line in enumerate(lines, 1):
            where = "%s:%d" % (name, n)
            try:
                value = json.loads(line)
            except ValueError as e:
                print("FAIL %s: not JSON: %s" % (where, e))
                failed += 1
                continue
            found = errors(schema, schema, value, "$")
            if validator:
                found += ["%s: %s" % ("/".join(map(str, e.path)) or "$", e.message)
                          for e in validator.iter_errors(value)]
            for e in found:
                print("FAIL %s: %s" % (where, e))
            failed += bool(found)
            if not found:
                print("ok   %s (%s)" % (where, "jsonschema and subset" if validator
                                          else "subset"))
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
