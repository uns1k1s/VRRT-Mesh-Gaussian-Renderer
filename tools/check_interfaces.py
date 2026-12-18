"""Find positional switches and retired interfaces in project sources.

Run python tools/check_interfaces.py from any directory. Use --review to list
individual bool inputs for inspection. This token scan does not establish what
an enum, pointer, shader name, or previous state means to its consumers.
"""
import argparse
import ast
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SKIP = ("src/tinygltf/", "src/stb_image.h", "shaders/vendor/")
EXTENSIONS = {".h", ".hpp", ".hxx", ".c", ".cc", ".cpp", ".cxx", ".inl", ".inc",
              ".hlsl", ".hlsli", ".in", ".py", ".ipp", ".tpp"}
RETIRED = {
    "TraceInputs", "BindMapping", "BindTracing", "DispatchMappingCompute", "VariablePipeline",
    "singleCandidate", "allowLastObject", "exactClient", "placeRequested_", "preserveProposal",
    "performUpdate", "addGlassCavities", "quiet", "classifySheet", "groupFilter",
    "filterCutout", "transformEdges", "rasterInput", "resampleMesh", "RecordBinding",
    "ExtractNode", "SppLegend", "RtgiAlphaAcceptedImpl", "exactBufferSize",
}
# Win32 specifies manual-reset and initial-state parameters in this order.
EXTERNAL = {"CreateEventW"}
VECTOR = re.compile(r"(?:bool|uint|int|float|half|double)[1-4](?:x[1-4])?$")
TOKEN = re.compile(
    r'(?P<skip>\s+|//[^\n]*|/\*.*?\*/)'
    r'|(?P<string>(?:u8|[LuU])?(?:R"(?P<mark>[^ ()\\]{0,16})\(.*?\)(?P=mark)"'
    r'|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'))'
    r'|[A-Za-z_]\w*|\d+(?:\.\d+)?\w*|::|->|&&|\|\||==|!=|<=|>=|[^\s]',
    re.DOTALL,
)
LITERALS = {"false", "true", "FALSE", "TRUE"}
TYPES = {"bool", "BOOL"}
COMPARISONS = {"==", "!=", "&&", "||", ">=", "<=", "<", ">"}
CONTROL = {"if", "switch", "while", "for", "catch", "sizeof", "decltype", "return", "static_assert"}


def tokenize(text):
    words, lines = [], []
    line = 1
    for token in TOKEN.finditer(text):
        if token.lastgroup != "skip":
            words.append('""' if token.lastgroup == "string" else token.group())
            lines.append(line)
        line += token.group().count("\n")
    return words, lines


def pairs(words):
    """Match delimiters independently so a conditional shader signature can cross #if arms."""
    opening = {")": "(", "]": "[", "}": "{"}
    stacks = {x: [] for x in opening.values()}
    end = {}
    for i, word in enumerate(words):
        if word in stacks:
            stacks[word].append(i)
        if word in opening and stacks[opening[word]]:
            end[stacks[opening[word]].pop()] = i
    # Angle brackets around template arguments must not split an outer parameter.
    angles = []
    for i, word in enumerate(words):
        if word in (";", "{", "}"):
            angles.clear()
        elif word == "<" and i and words[i - 1].isidentifier():
            angles.append(i)
        elif word == ">" and angles:
            start = angles.pop()
            name = words[start - 1]
            if (name == "template" or name[:1].isupper() or
                    words[start - 2] == "::" or words[i + 1:i + 2] == ["("] or
                    words[start + 1] in TYPES | LITERALS):
                end[start] = i
    return end


def arguments(words, end, start, stop):
    """Collapse nested expressions. Each nested call is inspected separately."""
    arg = []
    i = start
    while i < stop:
        word = words[i]
        if word == ",":
            yield arg
            arg = []
        elif i in end and end[i] < stop:
            if word == "(" and (not arg or arg[-1] == "="):
                arg.extend(words[i + 1:end[i]])
            elif word == "{" and not arg and end[i] > i + 1:
                items = list(arguments(words, end, i + 1, end[i]))
                arg.extend(items[0] if len(items) == 1 else ["{}"])
            else:
                arg.append(word + words[end[i]])
            i = end[i]
        else:
            arg.append(word)
        i += 1
    yield arg


def type_names(words):
    types = TYPES.copy()
    for i in range(3, len(words)):
        if words[i] in types and words[i - 1] == "=" and words[i - 3] == "using":
            types.add(words[i - 2])
        if words[i - 3] == "typedef" and words[i - 2] in types and words[i] == ";":
            types.add(words[i - 1])
    return types


def parameter(arg, types):
    if not arg:
        return False
    prefix = arg[:arg.index("=")] if "=" in arg else arg
    if not types.intersection(prefix) or "()" in prefix or "[]" in prefix or ";" in arg:
        return False
    if {"out", "inout", "*"}.intersection(prefix) or ("&" in prefix and "const" not in prefix):
        return False
    return all(w in ("&", "&&") or w.isidentifier() for w in prefix)


def value(arg, names, returns, position=None):
    if not arg or "?" in arg or "=" in arg:
        return False
    operations = set()
    i = 0
    while i < len(arg):
        if arg[i] in ("<", ">") and arg[i:i + 2] == [arg[i], arg[i]]:
            i += 2
            continue
        operations.add(arg[i])
        i += 1
    if arg[0] == "!" or COMPARISONS.intersection(operations):
        return True
    if arg[-1] in ("()", "{}") and len(arg) >= 2:
        return arg[-2] == "bool" or (arg[-1] == "()" and arg[-2] in returns)
    if len(arg) == 1 or (len(arg) > 2 and arg[-2] in (".", "->", "::")):
        if arg[-1] in LITERALS:
            return True
        if len(arg) > 1 or position is None:
            return arg[-1] in names
        return any(start < position < stop for start, stop in names.get(arg[-1], ()))
    return False


def declarators(words, end, start):
    """Keep a comma-separated declaration together across nested initializers."""
    while start + 1 < len(words) and words[start].isidentifier():
        cursor = start + 1
        initializer = []
        if words[cursor] == "{" and cursor in end:
            # auto x{true} is a bool. auto x = {true} is an initializer_list.
            stop = end[cursor]
            initializer = next(arguments(words, end, cursor + 1, stop))
            cursor = stop + 1
        elif words[cursor] == "=":
            begin = cursor + 1
            cursor = begin
            while cursor < len(words) and words[cursor] not in (",", ";", ")", "}"):
                cursor = end.get(cursor, cursor) + 1
            if begin < cursor and words[begin] != "{":
                initializer = next(arguments(words, end, begin, cursor))
        elif words[cursor] not in (",", ";", ")", ":"):
            return
        yield words[start], initializer
        if cursor >= len(words) or words[cursor] != ",":
            return
        start = cursor + 1


def symbols(words, end, types):
    names, returns = {}, set()
    scopes = []
    for i, kind in enumerate(words[:-2]):
        while scopes and end[scopes[-1]] < i:
            scopes.pop()
        if kind in ("(", "{") and i in end:
            scopes.append(i)
        if kind not in types and kind != "auto":
            continue
        # A function's bool parameter is not a variable in later functions.
        stop_scope = end[scopes[-1]] if scopes else len(words)
        if scopes and words[scopes[-1]] == "(":
            body = stop_scope + 1
            while body < len(words) and words[body] in ("const", "noexcept", "override", "mutable", "final"):
                body += 1
            if body in end and words[body] == "{":
                stop_scope = end[body]
        name, following = words[i + 1:i + 3]
        if kind in types and name == "&" and following.isidentifier() and i and words[i - 1] == "const":
            names.setdefault(following, []).append((i, stop_scope))
        if not name.isidentifier():
            continue
        if following == "(":
            if kind in types:
                returns.add(name)
            continue
        if following == "[":
            continue
        for variable, initializer in declarators(words, end, i + 1):
            if kind in types or value(initializer, names, returns):
                names.setdefault(variable, []).append((i, stop_scope))
    return names, returns


def scan_cpp(text, review):
    words, lines = tokenize(text)
    end = pairs(words)
    types = type_names(words)
    names, returns = symbols(words, end, types)
    templates = {stop: i for i, stop in end.items() if words[i] == "<"}
    outputs = {}
    for i, stop in end.items():
        if words[i] != "(" or not i or not words[i - 1].isidentifier():
            continue
        args = list(arguments(words, end, i + 1, stop))
        positions = {j for j, arg in enumerate(args, 1)
                     if types.intersection(arg) and ("out" in arg or "inout" in arg or
                                                    ("&" in arg and "const" not in arg))}
        if positions:
            outputs[words[i - 1], len(args)] = positions
    for i, word in enumerate(words):
        if word in RETIRED:
            yield lines[i], "retired " + word
        if i == 0 or word not in ("(", "{", "<") or i not in end:
            continue
        name = words[i - 1]
        if i - 1 in templates and word in ("(", "{"):
            before = templates[i - 1] - 1
            name = words[before]
        if name == "]" and word == "(":
            name = "lambda"
        if not name.isidentifier() or name in CONTROL or VECTOR.fullmatch(name):
            continue
        if word == "<" and name in ("vector", "array", "span", "tuple", "pair"):
            continue
        if word == "{" and (name in ("override", "const", "noexcept", "else", "try", "final") or
                            words[i - 2] in ("class", "struct", "enum", "namespace") or
                            words[i - 2] == ">" and "bool" in words[max(i - 9, 0):i - 2]):
            continue
        args = list(arguments(words, end, i + 1, end[i]))
        inputs = [j for j, arg in enumerate(args, 1) if parameter(arg, types)]
        if inputs:
            positions = inputs
            reason = "inputs"
        else:
            out = outputs.get((name, len(args)), ())
            positions = [j for j, arg in enumerate(args, 1)
                         if j not in out and value(arg, names, returns, i)]
            reason = "arguments"
        if len(positions) > 1 and (inputs or name not in EXTERNAL):
            yield lines[i], f"{name} has boolean {reason} at {positions}"
        elif inputs:
            review.append((lines[i], name, " ".join(args[inputs[0] - 1])))


def scan_python(text):
    tree = ast.parse(text)
    names = set()

    def boolean(node):
        return (isinstance(node, ast.Constant) and type(node.value) is bool or
                isinstance(node, ast.Name) and node.id in names or
                isinstance(node, ast.Compare) or
                isinstance(node, ast.UnaryOp) and isinstance(node.op, ast.Not) or
                isinstance(node, ast.Call) and getattr(node.func, "id", None) == "bool")

    for node in ast.walk(tree):
        if isinstance(node, ast.Assign) and boolean(node.value):
            names.update(t.id for t in node.targets if isinstance(t, ast.Name))
        elif isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef, ast.Lambda)):
            args = node.args.posonlyargs + node.args.args
            default = [None] * (len(args) - len(node.args.defaults)) + node.args.defaults
            flags = [a.arg for a, d in zip(args, default)
                     if getattr(a.annotation, "id", None) == "bool" or boolean(d)]
            names.update(flags)
            if len(flags) > 1:
                yield node.lineno, f"positional boolean parameters {flags}"
        elif isinstance(node, ast.Call) and sum(map(boolean, node.args)) > 1:
            yield node.lineno, "positional boolean arguments"
        if isinstance(node, ast.Name) and node.id in RETIRED:
            yield node.lineno, "retired " + node.id


def self_test():
    fixtures = json.loads((ROOT / "tests/interface_cases.json").read_text(encoding="utf-8"))
    count = 0
    for group, cases in fixtures.items():
        for text in cases:
            actual = list(scan_python(text) if group.startswith("python") else scan_cpp(text, []))
            if bool(actual) != group.endswith("reject"):
                raise RuntimeError(f"{group} case failed {text!r} => {actual}")
            count += 1
    print(f"Checked {count} interface fixtures")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--review", action="store_true", help="show single bool inputs for manual review")
    parser.add_argument("--self-test", action="store_true", help="only check passing and failing fixtures")
    parser.add_argument("--root", type=Path, default=ROOT, help="scan a separate checkout")
    parser.add_argument("files", nargs="*", type=Path, help="optional explicit files instead of project scan")
    args = parser.parse_args()
    self_test()
    if args.self_test:
        return 0
    root = args.root.resolve()
    files = args.files or sorted(
        path for folder in ("src", "shaders", "tests", "tools", "examples")
        for path in (root / folder).rglob("*")
        if path.suffix.lower() in EXTENSIONS and not path.relative_to(root).as_posix().startswith(SKIP))
    if not files:
        parser.error(f"no project files under {root}")
    print("Unmodified vendor files excluded:", ", ".join(SKIP))
    print("Fixed Win32 signatures:", ", ".join(sorted(EXTERNAL)))
    count = 0
    for path in files:
        review = []
        text = path.read_text(encoding="utf-8-sig")
        label = path.relative_to(root) if root in path.parents else path
        for line, problem in scan_python(text) if path.suffix == ".py" else scan_cpp(text, review):
            print(f"{label}:{line}: {problem}")
            count += 1
        if args.review:
            for line, name, declaration in review:
                print(f"review {label}:{line} {name}({declaration})")
    print(f"Scanned {len(files)} files, {count} violations")
    return int(count != 0)


if __name__ == "__main__":
    sys.exit(main())
