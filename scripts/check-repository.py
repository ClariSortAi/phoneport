"""Check portable docs, source-package inputs and accidental local artifacts."""
from pathlib import Path
import re
import subprocess

ROOT = Path(__file__).resolve().parents[1]
paths = subprocess.check_output(
    ["git", "ls-files", "--cached", "--others", "--exclude-standard", "-z"], cwd=ROOT,
).decode().split("\0")
errors = []

# iPhone notification code must never log a record's text and never swallow an error. The lint
# covers every file of the feature and the shared files it edits, the output calls those files use
# for logs and diagnostics (stdout of iosctl is its documented output, not a log), and the names
# that hold notification text.
NOTIFICATION_FILE = re.compile(
    r"(^|/)(ancs_[^/]*\.(h|cpp)|test_ancs_[^/]*\.cpp|notification_[^/]*\.(h|cpp)|Notifications\.cs)$")
SHARED_NOTIFICATION_FILES = {
    "app/src/main.cpp", "app/src/native_control.cpp", "app/src/native_control.h", "app/src/settings.cpp",
    "native-ble-prototype/native_hid_backend.cpp", "app/tools/iosctl/Mcp.cs", "app/tools/iosctl/Program.cs",
}
EMPTY_CATCH = re.compile(r"\bcatch\s*(\([^)]*\))?\s*\{\s*\}")
# Logs, stderr and debugger output: LOGI and friends, Log/LogX/XLog helpers (s_.Log, NotifyLog,
# LogMenu), OutputDebugString, Diagnostic, Trace, applog::Emergency, the printf family,
# Console.Error, Debug and Trace writes, and Mcp.cs's errors writer.
LOG_CALL = re.compile(
    r"(?<![\w.:>])(?:[\w]+(?:\.|::|->))*"
    r"(LOG[DIWE]|\w*Log\w*|log|OutputDebugString[AW]?|Diagnostic|Trace|Emergency|(?:sn|s|f|w|sw|fw|v|vf|vsn)?w?printf(?:_s)?"
    r"|(?:Console\.Error|Console\.Out|errors|Debug|Trace)\.Write(?:Line)?)\s*\(")
STREAM_LOG = re.compile(r"(?<![\w.:>])(?:std::)?(?:cerr|clog|wcerr|wclog)\s*<<")
DEFINITION_BEFORE = re.compile(r"\b(void|string|bool|int|auto|static)\s+(?:[\w]+\.)*$")
LOG_DEFINITION = re.compile(r"\b(?:void|bool|int)\s+((?:\w+::)*\w*Log\w*)\s*\(")
# Fields of a notification (NotificationRecord, AppAttributes), wherever they appear.
TEXT_FIELD = re.compile(r"\b(appId|appName|title|subtitle|message|phoneDate|uid|displayName)\b")
# Variables that hold records, pages or the pipe's JSON (not when they are a member of something else).
TEXT_HOLDER = {
    "cpp": re.compile(r"(?<![\w.>:])\b(json|body|frame|records|record|page|items|item|entries_|held_|buffer_)\b"),
    "cs": re.compile(r"(?<![\w.])\b(info|records|record|notifications|json|body|frame|raw|answer|reply|content)\b"),
}
PRIVATE_KEY = re.compile(r'\[\s*"(app_id|app_name|title|subtitle|message|phone_time|uid|notifications)"\s*\]')
# Members known not to hold notification text, by file: main.cpp's recorder notice.
SAFE_MEMBER = {"app/src/main.cpp": re.compile(r"\bnotice\s*\.\s*message\b")}


def blank_literals(text):
    """Comments and the contents of string and character literals become spaces (same length)."""
    out = list(text)
    i, n = 0, len(text)

    def blank(start, end):
        for k in range(start, min(end, n)):
            if out[k] != "\n":
                out[k] = " "

    while i < n:
        if text.startswith("//", i):
            end = text.find("\n", i)
            end = n if end < 0 else end
            blank(i, end)
            i = end
        elif text.startswith("/*", i):
            end = text.find("*/", i + 2)
            end = n if end < 0 else end + 2
            blank(i, end)
            i = end
        elif text.startswith('@"', i):  # C# verbatim string: "" is a quote, backslash is plain
            j = i + 2
            while j < n and not (text[j] == '"' and not text.startswith('""', j)):
                j += 2 if text.startswith('""', j) else 1
            blank(i + 2, j)
            i = j + 1
        elif text[i] == '"' and i > 0 and text[i - 1] == "R" and re.match(r'"[^()\\\s]{0,16}\(', text[i:]):
            delimiter = re.match(r'"([^()\\\s]{0,16})\(', text[i:]).group(1)
            end = text.find(")" + delimiter + '"', i)
            end = n if end < 0 else end
            blank(i + 1, end + len(delimiter) + 1)
            i = end + len(delimiter) + 2
        elif text[i] in "\"'":
            quote, j = text[i], i + 1
            while j < n and text[j] != quote and text[j] != "\n":
                j += 2 if text[j] == "\\" else 1
            blank(i + 1, j)
            i = j + 1
        else:
            i += 1
    return "".join(out)


def call_end(code, open_at):
    depth = 0
    for k in range(open_at, len(code)):
        if code[k] == "(":
            depth += 1
        elif code[k] == ")":
            depth -= 1
            if depth == 0:
                return k
    return len(code)


def log_function_parameters(code):
    """(body start, body end, parameter names) of each log helper defined in the file: inside one,
    its own parameters are what callers passed, and the callers are checked instead."""
    found = []
    for match in LOG_DEFINITION.finditer(code):
        open_at = match.end() - 1
        close_at = call_end(code, open_at)
        rest = code[close_at + 1:close_at + 40].lstrip()
        if not rest.startswith("{"):
            continue  # a declaration
        body_at = code.index("{", close_at)
        depth, end = 0, len(code)
        for k in range(body_at, len(code)):
            if code[k] == "{":
                depth += 1
            elif code[k] == "}":
                depth -= 1
                if depth == 0:
                    end = k
                    break
        names = set(re.findall(r"(\w+)\s*(?:=[^,]*)?(?:,|$)", code[open_at + 1:close_at]))
        found.append((body_at, end, names))
    return found


def notification_leaks(name, text, catches=True):
    """Messages for every log call in `text` that names notification text and, with `catches`,
    every empty catch. The shared files are checked for leaks only: their older empty catches
    are not part of this feature."""
    problems = []
    language = "cs" if name.endswith(".cs") else "cpp"
    code = blank_literals(text)
    for match in EMPTY_CATCH.finditer(code) if catches else ():
        line = code.count("\n", 0, match.start()) + 1
        problems.append(f"Empty catch in notification code: {name}:{line}")
    helpers = log_function_parameters(code)
    safe = SAFE_MEMBER.get(name)
    calls = []
    for match in LOG_CALL.finditer(code):
        if DEFINITION_BEFORE.search(code[max(0, match.start() - 40):match.start()]):
            continue  # the definition of a log function, not a call
        open_at = match.end() - 1
        calls.append((match.start(), open_at + 1, call_end(code, open_at)))
    for match in STREAM_LOG.finditer(code):
        end = code.find(";", match.end())
        calls.append((match.start(), match.end(), len(code) if end < 0 else end))
    for start, first, last in calls:
        arguments, original = code[first:last], text[first:last]
        if safe:
            arguments = safe.sub(lambda m: " " * len(m.group(0)), arguments)
        exempt = set()
        for body_at, body_end, names in helpers:
            if body_at < start < body_end:
                exempt |= names
        hits = []
        for found in TEXT_FIELD.finditer(arguments):
            after = arguments[found.end():]
            before = arguments[:found.start()].rstrip()
            # A C# anonymous-object member name (new{message=...}) names a key, not a variable.
            if language == "cs" and re.match(r"\s*=(?!=)", after) and before.endswith(("{", ",")):
                continue
            hits.append(found.group(1))
        hits += [found.group(1) for found in TEXT_HOLDER[language].finditer(arguments)]
        key = PRIVATE_KEY.search(original)
        if key:
            hits.append(key.group(1))
        hits = [hit for hit in hits if hit not in exempt]
        if hits:
            line = code.count("\n", 0, start) + 1
            problems.append(f"Log call names notification text ({hits[0]}): {name}:{line}")
    return problems


def check_notification_file(name, text):
    errors.extend(notification_leaks(name, text, catches=bool(NOTIFICATION_FILE.search(name))))


# The lint's own check: each of these lines writes notification text to a log or stderr and must
# be rejected; each clean line must pass.
LINT_MUST_REJECT = [
    ("app/src/notification_server.cpp", 'LOGI("[NOTIFY] pipe: answered %s", json.c_str());'),
    ("native-ble-prototype/ancs_client.cpp", 's_.Log("I", Prefix() + app.displayName);'),
    ("app/tools/iosctl/Notifications.cs", 'Console.Error.WriteLine(record["title"]);'),
    ("app/tools/iosctl/Notifications.cs", 'Log(Json.Serialize(info["notifications"]));'),
    ("app/src/main.cpp", 'LOGW("[NOTIFY] %s", page.records[0].subtitle.c_str());'),
    ("native-ble-prototype/native_hid_backend.cpp", "std::cerr << r.message << std::endl;"),
    ("app/tests/notification_server_check.cpp", 'std::fprintf(stderr, "%s\\n", body.c_str());'),
    ("app/tools/iosctl/Mcp.cs", 'errors.WriteLine("phoneport mcp: " + raw);'),
    ("app/src/native_control.cpp", "applog::Emergency(item.title.c_str());"),
    ("app/src/main.cpp", 'void LogAnswer(const std::string& line) { LOGI("%s %s", line.c_str(), json.c_str()); }'),
    ("app/tools/iosctl/Program.cs", "Trace.WriteLine(answer);"),
    ("app/src/notification_panel.cpp", 'OutputDebugStringW(item->message.c_str());'),
]
LINT_MUST_PASS = [
    ("app/tools/iosctl/Mcp.cs", 'static void Log(string message) { if(!Quiet)Console.Error.WriteLine("x: "+message); }'),
    ("app/tools/iosctl/Program.cs", 'Console.Error.WriteLine(Frames.Json.Serialize(new{status="warning",message=w}));'),
    ("app/tools/iosctl/Mcp.cs", 'Log("ready"+(server.notifications?"; with notifications":""));'),
    ("app/src/main.cpp", 'LOGE("[RECORD] failed: %ls", notice.message.c_str());'),
    ("app/src/main.cpp", 'LOGI("[SELFTEST] menu: %ls | id=%u", full.c_str(), info.wID);'),
    ("app/src/main.cpp", 'void NotifyLog(const char* level, const std::string& line) { LOGI("%s", line.c_str()); }'),
    ("app/tools/iosctl/Notifications.cs", 'output.WriteLine(McpServer.Json.Serialize(info));'),
]
for lint_name, lint_line in LINT_MUST_REJECT:
    if not notification_leaks(lint_name, lint_line + "\n"):
        errors.append(f"The notification lint misses a leaking line: {lint_line}")
for lint_name, lint_line in LINT_MUST_PASS:
    if notification_leaks(lint_name, lint_line + "\n"):
        errors.append(f"The notification lint rejects a clean line: {lint_line}")

for name in filter(None, paths):
    path = ROOT / name
    if not path.is_file():
        continue
    if any(part in {".deps", ".venv", "__pycache__", "build", "dist", ".local"} for part in path.relative_to(ROOT).parts):
        errors.append(f"Generated directory tracked: {name}")
    if path.suffix.lower() in {".exe", ".dll", ".obj", ".pdb", ".pcap", ".pcapng", ".pfx", ".key"}:
        errors.append(f"Local artifact tracked: {name}")
    if NOTIFICATION_FILE.search(name) or name in SHARED_NOTIFICATION_FILES:
        check_notification_file(name, path.read_text(encoding="utf-8-sig"))
    # Historical AirDrop research has its own evidence and path conventions.
    scoped = name.startswith(("app/", "native-ble-prototype/")) or name in {
        "README.md", "AGENTS.md", "CLAUDE.md", "FOR-AGENTS.md", "CONTRIBUTING.md", "SECURITY.md", "LICENSE.md",
        "docs/CLAUDE-CODE-REVIEW.md",
    }
    if not scoped or path.suffix.lower() not in {".md", ".txt", ".py", ".ps1", ".cpp", ".h", ".cs", ".json"}:
        continue
    text = path.read_text(encoding="utf-8-sig")
    if re.search(r"(?i)C:[\\/]Users[\\/]|C:[\\/]Dev[\\/]|b31ac1219e25a061|b75de3b6de19880e|JTRMAIN", text):
        errors.append(f"Machine-specific content: {name}")
    if path.suffix.lower() == ".md":
        if len(re.findall(r"(?m)^```", text)) % 2:
            errors.append(f"Unclosed code fence: {name}")
        for target in re.findall(r"\]\(([^)]+)\)", text):
            if "://" in target or target.startswith(("#", "mailto:")):
                continue
            target = target.split("#", 1)[0]
            if target and not (path.parent / target).exists():
                errors.append(f"Missing link in {name}: {target}")
for name in (
    "app/LICENSE", "native-ble-prototype/LICENSE-iphone-use",
    "native-ble-prototype/native_hid_backend.cpp", "app/scripts/observe-phone.py",
    ".github/workflows/ci.yml", "CONTRIBUTING.md", "SECURITY.md",
    "AGENTS.md", "CLAUDE.md", "FOR-AGENTS.md", "requirements-agent.txt",
    "app/packaging/Start-PhonePort.cmd",
    "app/tools/iosctl/Program.cs", "app/tools/iosctl/README.md",
    "native-ble-prototype/subscriber_selection.h",
    "native-ble-prototype/ancs_client.cpp", "native-ble-prototype/notification_store.h",
    "app/src/notification_server.cpp", "app/src/notification_wire.h", "app/tests/notification_server_check.cpp",
):
    if not (ROOT / name).is_file():
        errors.append(f"Missing repository input: {name}")
if errors:
    raise SystemExit("\n".join(errors))
print("Repository checks passed: portable docs, links, package inputs and artifact exclusions.")
