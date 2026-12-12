#!/usr/bin/env python3
"""Fake hancho-cli for the Kantoku regression suite.

Validates argv against hancho_cli_grammar.json (verbs, required/allowed flags
and positional counts), records every valid call as one JSON line in the file
named by FAKE_HANCHO_LOG, and answers with canned JSON from the file named by
FAKE_HANCHO_RESPONSES (keyed by verb) or a default.

Unknown verbs or flags exit 2 with {"ok": false, "error": ...}.
"""

import json
import os
import sys

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
GRAMMAR_PATH = os.path.join(SCRIPT_DIR, "hancho_cli_grammar.json")
DEFAULT_RESPONSE = {"ok": True, "id": "task_1"}


def load_grammar():
    with open(GRAMMAR_PATH, encoding="utf-8") as handle:
        return json.load(handle)


def fail(message):
    print(json.dumps({"ok": False, "error": message}))
    return 2


def split_globals(argv, grammar):
    """Returns (global values, remaining tokens). Global flags may appear anywhere."""
    values = {}
    rest = []
    index = 0
    while index < len(argv):
        token = argv[index]
        spec = grammar["global_flags"].get(token)
        if spec is None:
            rest.append(token)
            index += 1
            continue
        if spec.get("takes_value"):
            if index + 1 >= len(argv):
                raise ValueError(f"{token} requires a value")
            values[token] = argv[index + 1]
            index += 2
        else:
            values[token] = True
            index += 1
    return values, rest


def find_command(tokens, commands):
    """Matches the longest command key at the front of tokens."""
    for size in (2, 1):
        if len(tokens) >= size:
            key = " ".join(tokens[:size])
            if key in commands:
                return key, tokens[size:]
    return None, tokens


def parse_command(verb, tokens, command):
    flags = {}
    positionals = []
    index = 0
    specs = command.get("flags", {})
    while index < len(tokens):
        token = tokens[index]
        if token.startswith("-"):
            spec = specs.get(token)
            if spec is None:
                raise ValueError(f"unknown flag for '{verb}': {token}")
            if spec.get("takes_value"):
                if index + 1 >= len(tokens):
                    raise ValueError(f"{token} requires a value")
                flags[token] = tokens[index + 1]
                index += 2
            else:
                flags[token] = True
                index += 1
        else:
            positionals.append(token)
            index += 1
    for flag, spec in specs.items():
        if spec.get("required") and flag not in flags:
            raise ValueError(f"'{verb}' requires {flag}")
    bounds = command.get("positionals", {})
    low = bounds.get("min", 0)
    high = bounds.get("max")
    if len(positionals) < low:
        raise ValueError(
            f"'{verb}' expects at least {low} positional argument(s), got {len(positionals)}"
        )
    if high is not None and len(positionals) > high:
        raise ValueError(
            f"'{verb}' expects at most {high} positional argument(s), got {len(positionals)}"
        )
    return flags, positionals


def record(entry):
    path = os.environ.get("FAKE_HANCHO_LOG")
    if not path:
        return
    directory = os.path.dirname(os.path.abspath(path))
    if directory:
        os.makedirs(directory, exist_ok=True)
    with open(path, "a", encoding="utf-8") as handle:
        handle.write(json.dumps(entry) + "\n")


def canned_response(verb):
    path = os.environ.get("FAKE_HANCHO_RESPONSES")
    if path and os.path.isfile(path):
        with open(path, encoding="utf-8") as handle:
            responses = json.load(handle)
        if isinstance(responses, dict) and verb in responses:
            return responses[verb]
    return DEFAULT_RESPONSE


def main(argv):
    grammar = load_grammar()
    try:
        globals_seen, rest = split_globals(argv, grammar)
        verb, remainder = find_command(rest, grammar["commands"])
        if verb is None:
            raise ValueError(
                "unknown verb: " + (" ".join(rest[:2]) if rest else "(none)")
            )
        flags, positionals = parse_command(verb, remainder, grammar["commands"][verb])
    except ValueError as error:
        return fail(str(error))

    record(
        {
            "verb": verb,
            "argv": argv,
            "args": rest,
            "flags": flags,
            "positionals": positionals,
            "globalFlags": sorted(globals_seen),
            "json": bool(globals_seen.get("--json")),
            "dataDir": globals_seen.get("--data-dir"),
        }
    )
    print(json.dumps(canned_response(verb)))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
