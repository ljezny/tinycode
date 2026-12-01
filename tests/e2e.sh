#!/bin/sh
# e2e.sh - end-to-end tests: real tinycode binary against a scripted mock server.
# usage: sh tests/e2e.sh ./tinycode build/mock_server
# Plain POSIX sh so it also runs on Mac OS X 10.4.

abspath() { (cd "$(dirname "$1")" && echo "$(pwd)/$(basename "$1")"); }
TC=$(abspath "$1")
MOCK=$(abspath "$2")
ROOT=$(mktemp -d /tmp/tc_e2e.XXXXXX)
PASS=0
FAIL=0

ok()  { PASS=$((PASS + 1)); echo "  ok   $1"; }
bad() { FAIL=$((FAIL + 1)); echo "  FAIL $1"; [ -n "$T" ] && { echo "--- stdout:"; cat "$T/out"; echo "--- stderr:"; cat "$T/err"; } 2>/dev/null; }
check() { d=$1; shift; if "$@"; then ok "$d"; else bad "$d"; fi; }
has()   { grep -q -- "$2" "$1"; }
hasnt() { ! grep -q -- "$2" "$1"; }

# ---------- SSE response builders ----------
esc() { printf '%s' "$1" | sed 's/\\/\\\\/g; s/"/\\"/g'; }

sse_head() { printf '200\nContent-Type: text/event-stream\n%s\n' "$1"; }
ev() { printf 'event: %s\ndata: %s\n\n' "$1" "$2"; }
msg_start() { ev message_start '{"type":"message_start","message":{"id":"m","usage":{"input_tokens":100,"output_tokens":1}}}'; }
text_block() { # index text
    ev content_block_start "{\"type\":\"content_block_start\",\"index\":$1,\"content_block\":{\"type\":\"text\",\"text\":\"\"}}"
    ev content_block_delta "{\"type\":\"content_block_delta\",\"index\":$1,\"delta\":{\"type\":\"text_delta\",\"text\":\"$(esc "$2")\"}}"
    ev content_block_stop "{\"type\":\"content_block_stop\",\"index\":$1}"
}
tool_block() { # index id name json
    ev content_block_start "{\"type\":\"content_block_start\",\"index\":$1,\"content_block\":{\"type\":\"tool_use\",\"id\":\"$2\",\"name\":\"$3\",\"input\":{}}}"
    ev content_block_delta "{\"type\":\"content_block_delta\",\"index\":$1,\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":\"$(esc "$4")\"}}"
    ev content_block_stop "{\"type\":\"content_block_stop\",\"index\":$1}"
}
msg_end() { # stop_reason
    ev message_delta "{\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"$1\"},\"usage\":{\"output_tokens\":20}}"
    ev message_stop '{"type":"message_stop"}'
}
resp_text() { # file text [extra header]
    { sse_head "$3"; msg_start; text_block 0 "$2"; msg_end end_turn; } > "$1"
}
resp_tool() { # file id name json [text]
    { sse_head "$6"; msg_start; i=0
      if [ -n "$5" ]; then text_block 0 "$5"; i=1; fi
      tool_block $i "$2" "$3" "$4"; msg_end tool_use; } > "$1"
}

# ---------- harness ----------
freeform() { mkdir -p "$T/home/.tinycode" && printf 'Plan freely in small steps.\n' > "$T/home/.tinycode/plan-template.md"; }
setup() {
    T=$ROOT/$1
    mkdir -p "$T/script" "$T/log" "$T/work" "$T/home"
    S=$T/script
}
start_mock() {
    rm -f "$T/port"
    "$MOCK" "$T/port" "$T/script" "$T/log" &
    MPID=$!
    n=0
    while [ ! -s "$T/port" ] && [ $n -lt 10 ]; do sleep 1; n=$((n + 1)); done
    PORT=$(cat "$T/port")
    cat > "$T/cfg" <<EOF
profile = mock
mode = ask
mock.base_url = http://127.0.0.1:$PORT
mock.model = test-model
mock.api_key = test-key
ollama.base_url = http://127.0.0.1:1
$1
EOF
}
stop_mock() { kill $MPID 2>/dev/null; wait $MPID 2>/dev/null; }
run_tc() {
    (cd "$T/work" && HOME="$T/home" NO_COLOR=1 "$TC" --config "$T/cfg" "$@" > "$T/out" 2> "$T/err")
    RC=$?
}
run_tc_stdin() { # input, args...
    input=$1; shift
    (cd "$T/work" && printf '%b' "$input" | HOME="$T/home" NO_COLOR=1 "$TC" --config "$T/cfg" "$@" > "$T/out" 2> "$T/err")
    RC=$?
}

echo "e2e tests ($TC)"

# 1. plain text answer
setup text
resp_text "$S/resp_1" "Hello from mock!"
start_mock
run_tc -p "hi there"
stop_mock
check "text: exit code 0" [ "$RC" = 0 ]
check "text: streamed answer on stdout" has "$T/out" "Hello from mock!"
check "text: request has model" has "$T/log/req_1.json" '"model":"test-model"'
check "text: request has prompt" has "$T/log/req_1.json" '"text":"hi there"'
check "text: request streams" has "$T/log/req_1.json" '"stream":true'
check "text: api key header" has "$T/log/req_1.head" 'x-api-key: test-key'
check "text: anthropic-version header" has "$T/log/req_1.head" 'anthropic-version: 2023-06-01'
check "text: system prompt sent" has "$T/log/req_1.json" 'You are tinycode'
check "text: tools sent" has "$T/log/req_1.json" '"name":"edit_file"'
check "text: no cache_control by default" hasnt "$T/log/req_1.json" 'cache_control'

# 2. tool use (write_file) with chunked response, then final text; keep-alive
setup tool
resp_tool "$S/resp_1" toolu_1 write_file '{"path":"out/hello.txt","content":"hi there\n"}' "Creating the file." "X-Mock-Chunked: 1"
resp_text "$S/resp_2" "Done, file written."
start_mock
run_tc --mode auto -p "create hello"
stop_mock
check "tool: exit code 0" [ "$RC" = 0 ]
check "tool: file created" [ -f "$T/work/out/hello.txt" ]
check "tool: file content" has "$T/work/out/hello.txt" "hi there"
check "tool: second request has tool_result" has "$T/log/req_2.json" '"type":"tool_result","tool_use_id":"toolu_1"'
check "tool: assistant tool_use replayed" has "$T/log/req_2.json" '"type":"tool_use","id":"toolu_1"'
check "tool: final text printed" has "$T/out" "Done, file written."
check "tool: tool call logged on stderr" has "$T/err" "write_file(out/hello.txt)"
check "tool: keep-alive reused connection" [ "$(cat "$T/log/req_2.conn")" = 1 ]

# 3. permission denied in non-interactive ask mode
setup deny
resp_tool "$S/resp_1" toolu_2 bash '{"command":"touch pwned"}'
resp_text "$S/resp_2" "OK, not allowed."
start_mock
run_tc -p "touch it"
stop_mock
check "deny: command not executed" [ ! -f "$T/work/pwned" ]
check "deny: error result sent" has "$T/log/req_2.json" 'Permission denied'
check "deny: is_error flag" has "$T/log/req_2.json" '"is_error":true'

# 4. bash tool + multiple tool rounds + read_file
setup bash
resp_tool "$S/resp_1" t1 bash '{"command":"echo payload > f.txt && echo created"}'
resp_tool "$S/resp_2" t2 read_file '{"path":"f.txt"}'
resp_text "$S/resp_3" "The file says payload."
start_mock
run_tc --mode auto -p "go"
stop_mock
check "bash: exit 0" [ "$RC" = 0 ]
check "bash: output returned" has "$T/log/req_2.json" 'created'
check "bash: exit code reported" has "$T/log/req_2.json" 'exit code 0'
check "bash: read_file result" has "$T/log/req_3.json" '1\\tpayload'
check "bash: three requests" [ -f "$T/log/req_3.json" ] && [ ! -f "$T/log/req_4.json" ]

# 5. /goal: continues until goal_status done
setup goal
resp_tool "$S/resp_1" g1 write_file '{"path":"g.txt","content":"goal"}'
resp_text "$S/resp_2" "I wrote the file."
resp_tool "$S/resp_3" g2 goal_status '{"status":"done","summary":"g.txt created"}'
resp_text "$S/resp_4" "Goal complete."
start_mock
run_tc --mode auto -p "/goal create g.txt"
stop_mock
check "goal: exit 0" [ "$RC" = 0 ]
check "goal: file created" [ -f "$T/work/g.txt" ]
check "goal: goal in system prompt" has "$T/log/req_1.json" '<goal>'
check "goal: goal_status tool offered" has "$T/log/req_1.json" '"name":"goal_status"'
check "goal: continuation nudge sent" has "$T/log/req_3.json" 'Continue working toward the goal'
check "goal: done reported" has "$T/err" 'goal done'
check "goal: stops after done" [ ! -f "$T/log/req_5.json" ]

# 6. retry on 529 overloaded
setup retry
printf '529\nContent-Type: application/json\n\n{"type":"error","error":{"type":"overloaded_error","message":"Overloaded"}}' > "$S/resp_1"
resp_text "$S/resp_2" "Recovered."
start_mock
run_tc -p "x"
stop_mock
check "retry: exit 0" [ "$RC" = 0 ]
check "retry: notice shown" has "$T/err" 'retrying'
check "retry: answer after retry" has "$T/out" 'Recovered.'

# 7. API error is reported, exit code 1
setup apierr
printf '400\nContent-Type: application/json\n\n{"type":"error","error":{"type":"invalid_request_error","message":"bad thing happened"}}' > "$S/resp_1"
start_mock
run_tc -p "x"
stop_mock
check "apierr: exit 1" [ "$RC" = 1 ]
check "apierr: message shown" has "$T/err" 'bad thing happened'
check "apierr: no retry for 400" [ ! -f "$T/log/req_2.json" ]

# 8. non-streaming JSON reply is accepted
setup nonstream
printf '200\nContent-Type: application/json\n\n{"type":"message","role":"assistant","content":[{"type":"text","text":"plain json reply"}],"stop_reason":"end_turn","usage":{"input_tokens":1,"output_tokens":2}}' > "$S/resp_1"
start_mock
run_tc -p "x"
stop_mock
check "nonstream: answer printed" has "$T/out" 'plain json reply'

# 9. prompt caching annotations for cache-enabled profiles
setup cache
resp_text "$S/resp_1" "cached"
start_mock "mock.cache_control = 1"
run_tc -p "x"
stop_mock
check "cache: cache_control sent" has "$T/log/req_1.json" '"cache_control":{"type":"ephemeral"}'

# 10. interactive REPL via stdin: message, /cost, /compact, follow-up
setup repl
resp_text "$S/resp_1" "first answer"
resp_text "$S/resp_2" "SUMMARY-OF-CHAT"
resp_text "$S/resp_3" "after compact"
start_mock
run_tc_stdin 'hello\n/cost\n/compact\nagain\n/model\n/exit\n'
stop_mock
check "repl: exit 0" [ "$RC" = 0 ]
check "repl: answer" has "$T/out" 'first answer'
check "repl: /cost output" has "$T/out" 'requests: 1'
check "repl: compact request" has "$T/log/req_2.json" 'Summarize this conversation'
check "repl: summary carried over" has "$T/log/req_3.json" 'SUMMARY-OF-CHAT'
check "repl: old history dropped" hasnt "$T/log/req_3.json" 'first answer'
check "repl: /model output" has "$T/out" 'current: model test-model'
check "repl: history file" [ -f "$T/home/.tinycode/history" ]

# 11. /help, /mode, /profile, unknown command
setup cmds
start_mock
run_tc_stdin '/help\n/mode auto\n/profile\n/bogus\n/goal\n'
stop_mock
check "cmds: help" has "$T/out" '/compact'
check "cmds: mode" has "$T/out" 'permission mode: auto'
check "cmds: profiles listed" has "$T/out" '\* mock'
check "cmds: unknown" has "$T/out" 'unknown command /bogus'
check "cmds: no goal" has "$T/out" 'no active goal'

# 12. /models (Ollama /api/tags)
setup models
printf '200\nContent-Type: application/json\n\n{"models":[{"name":"qwen-a"},{"name":"qwen-b"}]}' > "$S/resp_1"
start_mock
run_tc -p "/models"
stop_mock
check "models: listed" has "$T/out" 'qwen-b'
check "models: hit /api/tags" has "$T/log/req_1.head" 'GET /api/tags'

# 13. missing API key for anthropic profile
setup nokey
start_mock
(unset ANTHROPIC_API_KEY; cd "$T/work" && HOME="$T/home" "$TC" --config "$T/cfg" --profile anthropic -p "x" > "$T/out" 2> "$T/err")
RC=$?
stop_mock
check "nokey: exit 1" [ "$RC" = 1 ]
check "nokey: message" has "$T/err" 'no API key'

# 14. connection refused is a clean error
setup refused
cat > "$T/cfg" <<EOF
profile = mock
mock.base_url = http://127.0.0.1:1
mock.model = m
EOF
run_tc -p "x"
check "refused: exit 1" [ "$RC" = 1 ]
check "refused: message" has "$T/err" 'cannot connect'

# 15. Ctrl-C interrupts a running bash tool
setup sigint
resp_tool "$S/resp_1" s1 bash '{"command":"sleep 30"}'
start_mock
(cd "$T/work" && HOME="$T/home" exec "$TC" --config "$T/cfg" --mode auto -p "sleep" > "$T/out" 2> "$T/err") &
TPID=$!
sleep 2
kill -INT $TPID 2>/dev/null
n=0
while kill -0 $TPID 2>/dev/null && [ $n -lt 5 ]; do sleep 1; n=$((n + 1)); done
if kill -0 $TPID 2>/dev/null; then kill -9 $TPID; RC=999; else wait $TPID; RC=$?; fi
stop_mock
check "sigint: exited promptly with error" [ "$RC" = 1 ]
check "sigint: interrupted message" has "$T/err" 'interrupted'

# 16. -p - reads the prompt from stdin
setup stdinprompt
resp_text "$S/resp_1" "got it"
start_mock
(cd "$T/work" && echo "prompt from stdin" | HOME="$T/home" "$TC" --config "$T/cfg" -p - > "$T/out" 2> "$T/err")
RC=$?
stop_mock
check "stdin: prompt sent" has "$T/log/req_1.json" 'prompt from stdin'

# 17. TINYCODE.md is included in the system prompt
setup notes
echo "PROJECT-RULE-42" > "$T/work/TINYCODE.md"
resp_text "$S/resp_1" "noted"
start_mock
run_tc -p "x"
stop_mock
check "notes: TINYCODE.md in system prompt" has "$T/log/req_1.json" 'PROJECT-RULE-42'

STEPS='[{"title":"Environment check","detail":"check cc","done_when":"cc --version works"},{"title":"Create files","detail":"a.txt","done_when":"a.txt exists"}]'

# 18. /plan feature in -p mode: structured plan saved as JSON + Markdown, not executed
setup plan
freeform
resp_tool "$S/resp_1" p1 create_plan "{\"title\":\"Tetris in C\",\"filename\":\"tetris-in-c\",\"steps\":$STEPS}"
resp_text "$S/resp_2" "Plan saved."
start_mock
run_tc -p "/plan feature naprogramuj tetris"
stop_mock
check "plan: exit 0" [ "$RC" = 0 ]
check "plan: json file" [ -f "$T/work/plans/tetris-in-c.json" ]
check "plan: md file" has "$T/work/plans/tetris-in-c.md" '\[ \] \*\*1. Environment check\*\*'
check "plan: json has steps" has "$T/work/plans/tetris-in-c.json" '"done_when":"a.txt exists","status":"pending"'
check "plan: task stored" has "$T/work/plans/tetris-in-c.json" '"task":"naprogramuj tetris"'
check "plan: template in prompt" has "$T/log/req_1.json" '<plan_template>'
check "plan: create_plan offered" has "$T/log/req_1.json" '"name":"create_plan"'
check "plan: no write tools offered" hasnt "$T/log/req_1.json" '"name":"write_file"'
check "plan: no bash offered" hasnt "$T/log/req_1.json" '"name":"bash"'
check "plan: web research allowed" has "$T/log/req_1.json" 'Web research is allowed'
check "plan: web_fetch offered" has "$T/log/req_1.json" '"name":"web_fetch"'
check "plan: not executed non-interactively" has "$T/log/req_2.json" 'it is not executed now'
check "plan: checklist shown" has "$T/err" 'Tetris in C  \[0/2\]'

# 19. create_plan is validated (missing done_when -> error, model fixes it)
setup planval
freeform
resp_tool "$S/resp_1" p1 create_plan '{"title":"X","steps":[{"title":"a","done_when":"ok"},{"title":"b"}]}'
resp_tool "$S/resp_2" p2 create_plan '{"title":"X","steps":[{"title":"a","done_when":"ok"},{"title":"b","done_when":"ok2"}]}'
resp_text "$S/resp_3" "saved"
start_mock
run_tc -p "/plan feature x"
stop_mock
check "planval: error returned" has "$T/log/req_2.json" 'has no done_when'
check "planval: fixed plan saved" [ -f "$T/work/plans/x.json" ]

# 20. approve in the REPL -> step-by-step execution with update_step, plan completes
setup planok
freeform
resp_tool "$S/resp_1" p1 create_plan "{\"title\":\"Make files\",\"filename\":\"make-files\",\"steps\":$STEPS}"
resp_tool "$S/resp_2" u1 update_step '{"id":1,"status":"in_progress"}'
resp_tool "$S/resp_3" b1 bash '{"command":"echo checked"}'
resp_tool "$S/resp_4" u2 update_step '{"id":1,"status":"done","note":"cc ran fine"}'
resp_tool "$S/resp_5" w1 write_file '{"path":"a.txt","content":"x"}'
resp_tool "$S/resp_6" u3 update_step '{"id":2,"status":"done","note":"a.txt written"}'
resp_text "$S/resp_7" "All done."
start_mock "mode = auto"
run_tc_stdin '/plan feature make files\ny\n/todo\n/exit\n'
stop_mock
check "planok: approval sent" has "$T/log/req_2.json" 'approved the plan'
check "planok: step tools offered" has "$T/log/req_2.json" '"name":"update_step"'
check "planok: full tools after approval" has "$T/log/req_2.json" '"name":"write_file"'
check "planok: current step in prompt" has "$T/log/req_3.json" 'CURRENT STEP 1: Environment check'
check "planok: step 2 becomes current" has "$T/log/req_5.json" 'CURRENT STEP 2: Create files'
check "planok: next-step hint" has "$T/log/req_5.json" 'Next: step 2: Create files'
check "planok: file created" [ -f "$T/work/a.txt" ]
check "planok: json all done" [ "$(grep -o '"status":"done"' "$T/work/plans/make-files.json" | wc -l | tr -d ' ')" = 2 ]
check "planok: evidence saved" has "$T/work/plans/make-files.md" 'Note: cc ran fine'
check "planok: complete notice" has "$T/out" 'plan complete'
check "planok: no extra requests" [ ! -f "$T/log/req_8.json" ]
check "planok: no thinking field by default" hasnt "$T/log/req_3.json" '"thinking":'
check "planok: /todo shows checklist" has "$T/out" 'done when: a.txt exists'
# stable prefix: the system prompt stays byte-identical while the plan advances
# (req 3-6; req 7 follows plan completion); the plan state travels as
# <plan_status> at the end of the last user message only, never in the history
sysof() { sed -n 's/.*"system":\(.*\),"tools":.*/\1/p' "$T/log/req_$1.json"; }
msgsof() { sed 's/.*"messages"://' "$T/log/req_$1.json"; }
tailof() { sed 's/.*"role":"user"//' "$T/log/req_$1.json"; }
sys_same=1; status_ok=1
for n in 4 5 6; do
    [ "$(sysof $n)" = "$(sysof 3)" ] || sys_same=0
    tailof $n | grep -q '<plan_status>' || status_ok=0
    [ "$(msgsof $n | grep -o '<plan_status>' | wc -l | tr -d ' ')" = 1 ] || status_ok=0
done
check "planok: system prompt non-empty" [ -n "$(sysof 3)" ]
check "planok: system prompt identical across plan steps" [ "$sys_same" = 1 ]
check "planok: status pointer in system prompt" sh -c 'echo "$1" | grep -q "<plan_status> block"' x "$(sysof 3)"
check "planok: no step state in system prompt" sh -c '! echo "$1" | grep -q -e "CURRENT STEP [0-9]" -e "<plan title="' x "$(sysof 5)"
check "planok: plan_status once, in the last user message" [ "$status_ok" = 1 ]
check "planok: step 2 status in last message" sh -c 'echo "$1" | grep -q "CURRENT STEP 2: Create files"' x "$(tailof 5)"

# 21. done without evidence is rejected; model stops early -> tinycode nudges it on
setup plannudge
mkdir -p "$T/work/plans"
printf '{"title":"P","task":"t","steps":[{"id":1,"title":"First","detail":"","done_when":"f exists","status":"pending","note":""},{"id":2,"title":"Second","detail":"","done_when":"g exists","status":"pending","note":""}]}' > "$T/work/plans/p.json"
resp_tool "$S/resp_1" u1 update_step '{"id":1,"status":"done"}'
resp_text "$S/resp_2" "I will continue later."
resp_tool "$S/resp_3" u2 update_step '{"id":1,"status":"done","note":"f created"}'
resp_tool "$S/resp_4" u3 update_step '{"id":2,"status":"skipped","note":"not needed"}'
resp_tool "$S/resp_5" u4 update_step '{"id":2,"status":"done","note":"g created"}'
resp_text "$S/resp_6" "finished"
start_mock "mode = auto"
run_tc -p "/plan resume"
stop_mock
check "plannudge: evidence required" has "$T/log/req_2.json" 'give evidence in'
check "plannudge: continuation nudge" has "$T/log/req_3.json" 'Continue executing the plan'
check "plannudge: finished" has "$T/err" 'plan complete'
check "plannudge: skip needs approval" has "$T/log/req_5.json" "Skipping needs the user's approval"
check "plannudge: step done instead" has "$T/work/plans/p.md" '\[x\] \*\*2. Second'

# 21b. reminder after N tool calls without a plan update
setup planremind
mkdir -p "$T/work/plans"
printf '{"title":"R","steps":[{"id":1,"title":"Only","done_when":"echo works","status":"in_progress"}]}' > "$T/work/plans/r.json"
resp_tool "$S/resp_1" b1 bash '{"command":"echo 1"}'
resp_tool "$S/resp_2" b2 bash '{"command":"echo 2"}'
resp_tool "$S/resp_3" u1 update_step '{"id":1,"status":"done","note":"echo printed"}'
resp_text "$S/resp_4" "ok"
start_mock "mode = auto
plan_remind = 2"
run_tc -p "/plan resume r"
stop_mock
check "planremind: reminder injected" has "$T/log/req_3.json" '<reminder>You are on plan step 1: Only'
check "planremind: no reminder before" hasnt "$T/log/req_2.json" '<reminder>'

# 21c. blocked step stops the run
setup planblock
mkdir -p "$T/work/plans"
printf '{"title":"B","steps":[{"id":1,"title":"Deploy","done_when":"deployed","status":"pending"},{"id":2,"title":"Check","done_when":"ok","status":"pending"}]}' > "$T/work/plans/b.json"
resp_tool "$S/resp_1" u1 update_step '{"id":1,"status":"blocked","note":"need the API key"}'
resp_text "$S/resp_2" "I need the API key from you."
start_mock "mode = auto"
run_tc -p "/plan resume"
stop_mock
check "planblock: blocked notice" has "$T/err" 'plan blocked at step 1: need the API key'
check "planblock: stops" [ ! -f "$T/log/req_3.json" ]

# 21d. rejected with feedback -> revised plan overwrites the same file
setup planfb
freeform
resp_tool "$S/resp_1" p1 create_plan "{\"title\":\"First\",\"filename\":\"first-name\",\"steps\":$STEPS}"
resp_tool "$S/resp_2" p2 create_plan "{\"title\":\"Revised\",\"filename\":\"other-name\",\"steps\":$STEPS}"
resp_text "$S/resp_3" "OK, stopping."
start_mock
run_tc_stdin '/plan feature do x\nn\nmake it shorter\nn\n\n/exit\n'
stop_mock
check "planfb: feedback sent" has "$T/log/req_2.json" 'make it shorter'
check "planfb: still in plan mode" has "$T/log/req_2.json" 'PLAN MODE is active'
check "planfb: revision overwrote same file" has "$T/work/plans/first-name.json" '"title":"Revised"'
check "planfb: no second file" [ ! -f "$T/work/plans/other-name.json" ]
check "planfb: not approved message" has "$T/log/req_3.json" 'did not approve the plan and gave no feedback'

# 21e. /todo manual edits and /plan template
setup todo
mkdir -p "$T/work/plans"
printf '{"title":"T","steps":[{"id":1,"title":"One","done_when":"x","status":"pending"},{"id":2,"title":"Two","done_when":"y","status":"pending"}]}' > "$T/work/plans/t.json"
resp_text "$S/resp_1" "ok"
start_mock "goal_max_turns = 0"
run_tc_stdin '/plan resume t\n/todo done 1 checked by hand\n/todo add Three | z exists\n/todo skip 2\n/todo\n/plan template\n/exit\n'
stop_mock
check "todo: done saved" has "$T/work/plans/t.json" '"note":"checked by hand"'
check "todo: added step" has "$T/work/plans/t.json" '"title":"Three","detail":"","done_when":"z exists"'
check "todo: skip saved" has "$T/work/plans/t.md" '\[-\] \*\*2. Two'
check "todo: progress shown" has "$T/out" 'T  \[2/3\]'
check "todo: template created" [ -f "$T/home/.tinycode/plan-templates/feature.md" ]
check "todo: template content" has "$T/out" 'Environment check'

# 21f. plan guards: generated plan files, revise summary, new /plan sets the old plan aside
setup planguard
mkdir -p "$T/work/plans"
printf '{"title":"Old","steps":[{"id":1,"title":"One","done_when":"x","status":"done"},{"id":2,"title":"Two","done_when":"y","status":"pending"}]}' > "$T/work/plans/s.json"
resp_tool "$S/resp_1" w1 write_file '{"path":"/somewhere/.tinycode/plans/s.md","content":"# hand edited"}'
resp_tool "$S/resp_2" r1 revise_plan '{"steps":[{"title":"New","done_when":"z"}]}'
resp_text "$S/resp_3" "ok"
resp_tool "$S/resp_4" u1 update_step '{"id":2,"status":"done","note":"x"}'
resp_tool "$S/resp_5" b1 bash '{"command":"echo hi"}'
resp_text "$S/resp_6" "planning"
start_mock "goal_max_turns = 0"
run_tc_stdin '/plan resume s\n/plan task spust appku\n/exit\n'
stop_mock
check "planguard: plan file write refused" has "$T/log/req_2.json" 'generated by tinycode from the plan'
check "planguard: revise_plan refused" has "$T/log/req_3.json" 'the plan is approved and fixed'
check "planguard: no plan-changing tools offered" hasnt "$T/log/req_3.json" '"name":"revise_plan","description"'
check "planguard: no add_step offered" hasnt "$T/log/req_3.json" '"name":"add_step","description"'
check "planguard: plan mode has no step tools" hasnt "$T/log/req_5.json" '"name":"update_step","description"'
check "planguard: plan mode has create_plan" has "$T/log/req_5.json" '"name":"create_plan","description"'
check "planguard: execution has no create_plan" hasnt "$T/log/req_3.json" '"name":"create_plan","description"'
check "planguard: old plan set aside" has "$T/out" 'set aside - /plan resume s continues it'
check "planguard: old step tools blocked" has "$T/log/req_5.json" 'preparing a NEW plan'
check "planguard: bash hint in plan mode" has "$T/log/req_6.json" 'Put this action into a step of the plan'

# 21g. skipping a step of the approved plan needs the user's OK
setup planskip
mkdir -p "$T/work/plans"
printf '{"title":"K","steps":[{"id":1,"title":"One","done_when":"x","status":"done","note":"ok"},{"id":2,"title":"Two","done_when":"y","status":"pending"},{"id":3,"title":"Three","done_when":"z","status":"pending"}]}' > "$T/work/plans/k.json"
resp_tool "$S/resp_1" s2 update_step '{"id":2,"status":"skipped","note":"already there"}'
resp_tool "$S/resp_2" s3 update_step '{"id":3,"status":"skipped","note":"boring"}'
resp_tool "$S/resp_3" d3 update_step '{"id":3,"status":"done","note":"z checked"}'
resp_text "$S/resp_4" "done"
start_mock "goal_max_turns = 0"
run_tc_stdin '/plan resume k\ny\nn\n/exit\n'
stop_mock
check "planskip: user asked" has "$T/out" 'the model wants to skip step 2'
check "planskip: allowed skip saved" has "$T/log/req_2.json" 'Step 2 is now skipped'
check "planskip: refused skip" has "$T/log/req_3.json" 'The user did not allow skipping step 3'
check "planskip: plan completes" has "$T/out" 'plan complete'

# 21h. a response with neither text nor a tool call (thinking only) -> nudged to continue
setup silent
resp_text "$S/resp_1" ""
resp_text "$S/resp_2" "answer"
start_mock
run_tc -p "ahoj"
stop_mock
check "silent: nudged" has "$T/log/req_2.json" 'You stopped after thinking'
check "silent: answer shown" has "$T/out" 'answer'

# 22. skills: listed in system prompt, loaded via tool, /skills, /<skill> args
setup skills
mkdir -p "$T/home/.tinycode/skills/greet" "$T/work/.tinycode/skills/release"
printf -- '---\nname: greet\ndescription: Greets people politely\n---\nAlways answer with GREET-BODY.\n' > "$T/home/.tinycode/skills/greet/SKILL.md"
printf -- '---\ndescription: Project release steps\n---\nRun RELEASE-BODY.\n' > "$T/work/.tinycode/skills/release/SKILL.md"
resp_tool "$S/resp_1" k1 skill '{"name":"greet"}'
resp_text "$S/resp_2" "hello!"
resp_text "$S/resp_3" "releasing"
start_mock
run_tc -p "say hi"
cp "$T/out" "$T/out1"
run_tc -p "/release v1.2"
cp "$T/out" "$T/out2"
run_tc -p "/skills"
stop_mock
check "skills: listed in system prompt" has "$T/log/req_1.json" 'greet: Greets people politely'
check "skills: project skill listed" has "$T/log/req_1.json" 'release: Project release steps'
check "skills: skill tool offered" has "$T/log/req_1.json" '"name":"skill"'
check "skills: tool returns body" has "$T/log/req_2.json" 'GREET-BODY'
check "skills: /release injects body" has "$T/log/req_3.json" 'RELEASE-BODY'
check "skills: /release passes args" has "$T/log/req_3.json" 'Arguments from the user: v1.2'
check "skills: /skills lists" has "$T/out" '/greet'
check "skills: project marked" has "$T/out" '(project)'

# 23. no skills -> no skill tool
setup noskills
resp_text "$S/resp_1" "x"
start_mock
run_tc -p "x"
stop_mock
check "noskills: no skill tool" hasnt "$T/log/req_1.json" '"name":"skill"'

# 24. images: @path and drag&drop paths in the prompt become image blocks
setup images
printf '\211PNG\r\n\032\nFAKEPNGDATA' > "$T/work/shot.png"
mkdir -p "$T/work/my dir" && cp "$T/work/shot.png" "$T/work/my dir/second shot.png"
printf 'just text' > "$T/work/notes.png"
resp_text "$S/resp_1" "I see a picture."
resp_tool "$S/resp_2" i1 read_file '{"path":"shot.png"}'
resp_text "$S/resp_3" "Looked at it."
resp_text "$S/resp_4" "Clipboard-free image."
start_mock
run_tc -p "what is in @shot.png and my\ dir/second\ shot.png and @notes.png?"
cp "$T/err" "$T/err1"
run_tc -p "read shot.png and describe it"
run_tc_stdin '/image shot.png\ndescribe the attached image\n/exit\n'
stop_mock
check "images: two image blocks sent" [ "$(grep -o '"type":"image"' "$T/log/req_1.json" | wc -l | tr -d ' ')" = 2 ]
check "images: media type" has "$T/log/req_1.json" '"media_type":"image/png"'
check "images: base64 data" has "$T/log/req_1.json" 'iVBORw0KGgpGQUtFUE5HREFUQQ=='
check "images: attach notice" has "$T/err1" 'image #2'
check "images: text kept" has "$T/log/req_1.json" 'what is in @shot.png'
check "images: read_file returns image" has "$T/log/req_3.json" '"type":"tool_result","tool_use_id":"i1","content":\[{"type":"image"'
check "images: /image attaches to next message" has "$T/log/req_4.json" '"type":"image"'
check "images: /image message text" has "$T/log/req_4.json" 'describe the attached image'

# 25. degenerate repetition is cut off and the model is nudged to act
setup loop
para="Wait, I am in plan mode and the user said yes, so I should call exit_plan_mode. Hmm. "
rep=""; i=0; while [ $i -lt 30 ]; do rep="$rep$para"; i=$((i + 1)); done
{ sse_head; msg_start
  ev content_block_start '{"type":"content_block_start","index":0,"content_block":{"type":"thinking","thinking":""}}'
  i=0; while [ $i -lt 30 ]; do
    ev content_block_delta "{\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"thinking_delta\",\"thinking\":\"$para\"}}"
    i=$((i + 1)); done
  msg_end end_turn; } > "$S/resp_1"
resp_text "$S/resp_2" "Acting now."
start_mock
run_tc -p "do it"
stop_mock
check "loop: recovered, exit 0" [ "$RC" = 0 ]
check "loop: notice shown" has "$T/err" 'stuck repeating'
check "loop: nudge sent" has "$T/log/req_2.json" 'kept repeating the same'
check "loop: final answer" has "$T/out" 'Acting now.'

# 26. plain "ano" in plan mode becomes an explicit exit_plan_mode instruction
setup planyes
resp_text "$S/resp_1" "Here is my plan: 1. do x. Shall I proceed?"
resp_text "$S/resp_2" "ok"
start_mock
run_tc_stdin '/plan feature do x\nano\n/exit\n'
stop_mock
check "planyes: approval hint" has "$T/log/req_2.json" 'Call create_plan now'
check "planyes: no hint outside plan" hasnt "$T/log/req_1.json" 'Call create_plan now'

# 27. context size detected from the server (/api/ps), auto-compact at threshold
setup ctx
printf '200\nContent-Type: application/json\n\n{"models":[{"name":"test-model","model":"test-model","context_length":4096}]}' > "$S/resp_1"
{ sse_head; ev message_start '{"type":"message_start","message":{"usage":{"input_tokens":3500,"output_tokens":1}}}'
  text_block 0 "big answer"; msg_end end_turn; } > "$S/resp_2"
resp_text "$S/resp_3" "SUMMARY-CTX"
resp_text "$S/resp_4" "after"
start_mock "mock.detect_context = 1"
run_tc_stdin 'hello\n/context\nnext\n/exit\n'
stop_mock
check "ctx: asked /api/ps" has "$T/log/req_1.head" 'GET /api/ps'
check "ctx: auto-compacted at 80%" has "$T/log/req_3.json" 'Summarize this conversation'
check "ctx: compaction notice" has "$T/out" 'reached 80%'
check "ctx: /context shows server limit" has "$T/out" 'context size: 4.1k tokens (server)'
check "ctx: summary used afterwards" has "$T/log/req_4.json" 'SUMMARY-CTX'

# 28. configured context_limit wins and no detection happens
setup ctxcfg
resp_text "$S/resp_1" "x"
start_mock "mock.detect_context = 1
mock.context_limit = 50000"
run_tc_stdin '/context\n'
stop_mock
check "ctxcfg: no server query" [ ! -f "$T/log/req_1.head" ]
check "ctxcfg: config limit shown" has "$T/out" '50k tokens (config)'

# 29. plan without a usable filename is named after its title
setup planhead
freeform
resp_tool "$S/resp_1" p1 create_plan "{\"filename\":\".md\",\"title\":\"Dice STL Generator\",\"steps\":$STEPS}"
resp_text "$S/resp_2" "saved"
start_mock
run_tc -p "/plan feature dice"
stop_mock
check "planhead: named from title" [ -f "$T/work/plans/dice-stl-generator.json" ]

# 30a. classic phase template: phases are enforced and shown
setup phases
mkdir -p "$T/home/.tinycode"
printf '## Phases\n- environment: Environment check - tools\n- analysis: Analysis of the current state - inspect\n- design: Solution design - decide\n- implementation: Implementation - code\n- build: Build - build\n- tests: Tests - test\n- docs?: Documentation - readme\n' > "$T/home/.tinycode/plan-template.md"
resp_tool "$S/resp_1" p1 create_plan '{"title":"Tetris","steps":[{"phase":"environment","title":"Check cc","done_when":"cc works"},{"phase":"implementation","title":"Code","done_when":"builds"}]}'
FULL='{"title":"Tetris","filename":"tetris","steps":[{"phase":"environment","title":"Check cc","done_when":"cc works"},{"phase":"analysis","title":"Look at dir","done_when":"listed"},{"phase":"design","title":"Pick files","done_when":"decided"},{"phase":"implementation","title":"Code","done_when":"compiles"},{"phase":"build","title":"make","done_when":"make ok"},{"phase":"tests","title":"Tests","done_when":"tests pass"},{"phase":"docs","title":"README","done_when":"README exists"}]}'
resp_tool "$S/resp_2" p2 create_plan "$FULL"
resp_text "$S/resp_3" "saved"
start_mock
run_tc -p "/plan feature tetris"
stop_mock
check "phases: template phases in prompt" has "$T/log/req_1.json" 'analysis: Analysis of the current state'
check "phases: missing phase rejected" has "$T/log/req_2.json" 'step for the required phase \\"analysis\\"'
check "phases: plan saved" [ -f "$T/work/plans/tetris.json" ]
check "phases: md grouped by phase" has "$T/work/plans/tetris.md" '## Solution design'
check "phases: json keeps phase" has "$T/work/plans/tetris.json" '"phase":"build"'
check "phases: checklist grouped" has "$T/err" 'Analysis of the current state'

# 30b. SDLC default template: questions, requirements, docs, iterations, gates, verification
setup sdlc
REQ='"requirements":[{"id":"R1","text":"adds two numbers","acceptance":"./calc 2 + 3 prints 5"}]'
PREP='"steps":[{"phase":"environment","title":"Check cc","done_when":"cc works"},{"phase":"analysis","title":"Look around","done_when":"dir listed"},{"phase":"design","title":"Pick files","done_when":"calc.c decided"}]'
resp_tool "$S/resp_1" q1 create_plan '{"title":"Calc","questions":["Support decimals?"]}'
resp_tool "$S/resp_2" p1 create_plan "{\"title\":\"Calc\",\"filename\":\"calc\",$REQ,$PREP,\"iterations\":[{\"title\":\"Addition\",\"covers\":[\"R1\"],\"detail\":\"calc.c\",\"test\":\"./calc 2 + 3\"}]}"
resp_tool "$S/resp_3" s1 update_step '{"id":1,"status":"done","note":"cc 15"}'
resp_tool "$S/resp_4" s2 update_step '{"id":2,"status":"done","note":"empty dir"}'
resp_tool "$S/resp_5" d1 write_file '{"path":"plans/calc.analysis.md","content":"# Analysis\n\n## Current state\nEmpty directory, nothing to reuse.\n\n## Relevant files\nNone yet.\n\n## Constraints and risks\nOnly cc is available.\n"}'
resp_tool "$S/resp_6" s2b update_step '{"id":2,"status":"done","note":"empty dir, see analysis doc"}'
resp_tool "$S/resp_7" c1 confirm_plan '{"summary":"plan holds"}'
resp_tool "$S/resp_8" d2 write_file '{"path":"plans/calc.design.md","content":"# Design\n\n## Structure\nOne program.\n\n## Files\ncalc.c, Makefile\n\n## Interfaces\nmain(argc, argv)\n\n## Requirements coverage\nR1: calc.c main\n"}'
resp_tool "$S/resp_9" s3 update_step '{"id":3,"status":"done","note":"single calc.c"}'
resp_tool "$S/resp_10" c2 confirm_plan '{"summary":"plan holds"}'
resp_tool "$S/resp_11" w1 write_file '{"path":"calc.c","content":"int main(){return 0;}\n"}'
resp_tool "$S/resp_12" s4 update_step '{"id":4,"status":"done","note":"written"}'
resp_tool "$S/resp_13" s5 update_step '{"id":5,"status":"done","note":"built"}'
resp_tool "$S/resp_14" b1 bash '{"command":"true"}'
resp_tool "$S/resp_15" s5b update_step '{"id":5,"status":"done","note":"built"}'
resp_tool "$S/resp_16" b2 bash '{"command":"true"}'
resp_tool "$S/resp_17" s6 update_step '{"id":6,"status":"done","note":"tests ok"}'
resp_tool "$S/resp_18" s7 update_step '{"id":7,"status":"done","note":"reviewed"}'
resp_tool "$S/resp_19" r1 read_file '{"path":"calc.c"}'
resp_tool "$S/resp_20" s7b update_step '{"id":7,"status":"done","note":"no issues"}'
resp_tool "$S/resp_21" s8 update_step '{"id":8,"status":"done","note":"verified"}'
resp_tool "$S/resp_22" v1 verify_requirement '{"id":"R1","status":"verified","evidence":"./calc 2 + 3 printed 5"}'
resp_tool "$S/resp_23" s8b update_step '{"id":8,"status":"done","note":"R1 verified"}'
resp_text "$S/resp_24" "finished"
start_mock "mode = auto"
run_tc_stdin '/plan feature kalkulacka\nno decimals\ny\n/exit\n'
stop_mock
check "sdlc: question asked" has "$T/out" 'Q1: Support decimals?'
check "sdlc: answer sent" has "$T/log/req_2.json" 'A: no decimals'
check "sdlc: template is SDLC" has "$T/log/req_1.json" 'iterations: Iterations'
check "sdlc: requirements shown" has "$T/out" 'R1'
check "sdlc: approval sent" has "$T/log/req_3.json" 'approved the plan'
check "sdlc: analysis doc demanded" has "$T/log/req_5.json" 'write its document first: exactly plans/calc.analysis.md (write_file, full path /'
check "sdlc: doc path in prompt" has "$T/log/req_4.json" 'produces the document plans/calc.analysis.md'
check "sdlc: analysis checkpoint" has "$T/log/req_7.json" 'CHECKPOINT: phase'
check "sdlc: doc content at checkpoint" has "$T/log/req_7.json" 'Only cc is available.'
check "sdlc: docs listed in journal" has "$T/log/req_11.json" 'Document (Analysis of the current state): plans/calc.analysis.md'
check "sdlc: build needs command" has "$T/log/req_14.json" 'needs a successful command'
check "sdlc: review needs reading" has "$T/log/req_19.json" 'read_file these files'
check "sdlc: review refers to design" has "$T/log/req_19.json" 'Check the code against the design in plans/calc.design.md'
check "sdlc: verification gate" has "$T/log/req_22.json" 'R1 (not verified)'
check "sdlc: requirement verified" has "$T/work/plans/calc.json" '"status":"verified","evidence":"./calc 2 + 3 printed 5"'
check "sdlc: md iteration header" has "$T/work/plans/calc.md" '### Iteration 1: Addition (R1)'
check "sdlc: md requirements" has "$T/work/plans/calc.md" '## Requirements (1/1 verified)'
check "sdlc: md links docs" has "$T/work/plans/calc.md" '\[calc.design.md\](calc.design.md)'
check "sdlc: complete" has "$T/out" 'plan complete'
check "sdlc: no extra requests" [ ! -f "$T/log/req_25.json" ]

# 31. output limit: text-only cut-off -> nudge and continue; truncated tool call not run
setup maxtok
{ sse_head; msg_start; text_block 0 "Here is the code: function a() {"; msg_end max_tokens; } > "$S/resp_1"
{ sse_head; msg_start
  ev content_block_start '{"type":"content_block_start","index":0,"content_block":{"type":"tool_use","id":"w1","name":"write_file","input":{}}}'
  ev content_block_delta '{"type":"content_block_delta","index":0,"delta":{"type":"input_json_delta","partial_json":"{\"path\":\"game.js\",\"content\":\"var a"}}'
  ev content_block_stop '{"type":"content_block_stop","index":0}'
  msg_end max_tokens; } > "$S/resp_2"
resp_tool "$S/resp_3" w2 write_file '{"path":"game.js","content":"var a = 1;\n"}'
resp_tool "$S/resp_4" w3 write_file '{"path":"game.js","content":"var b = 2;\n","append":true}'
resp_text "$S/resp_5" "Written in parts."
start_mock "mode = auto"
run_tc -p "write game.js"
stop_mock
check "maxtok: exit 0" [ "$RC" = 0 ]
check "maxtok: cut-off notice" has "$T/err" 'cut off at the output limit'
check "maxtok: continue nudge" has "$T/log/req_2.json" 'cut off by the output limit (max_tokens) before you'
check "maxtok: truncated call reported" has "$T/log/req_3.json" 'was NOT executed'
check "maxtok: no internal flag leaked" hasnt "$T/log/req_3.json" '__truncated'
check "maxtok: appended file" [ "$(cat "$T/work/game.js")" = "var a = 1;
var b = 2;" ]
check "maxtok: max_tokens sent" has "$T/log/req_1.json" '"max_tokens":16384'

# 32. model not loaded yet: no guessing from the model maximum, /api/ps asked again later
setup ctxlate
printf '200\nContent-Type: application/json\n\n{"models":[]}' > "$S/resp_1"
printf '200\nContent-Type: application/json\n\n{"parameters":"temperature 1","model_info":{"x.context_length":262144}}' > "$S/resp_2"
resp_text "$S/resp_3" "hello"
printf '200\nContent-Type: application/json\n\n{"models":[{"name":"test-model","context_length":32768}]}' > "$S/resp_4"
start_mock "mock.detect_context = 1"
run_tc_stdin 'hi\n/context\n'
stop_mock
check "ctxlate: show asked" has "$T/log/req_2.head" 'POST /api/show'
check "ctxlate: ps asked after response" has "$T/log/req_4.head" 'GET /api/ps'
check "ctxlate: real size used" has "$T/out" 'context size: 33k tokens (server)'
check "ctxlate: model max not used" hasnt "$T/out" '262k'

# 33. /model picker lists server models and switches by number
setup picker
printf '200\nContent-Type: application/json\n\n{"models":[{"name":"qwen-a","details":{"parameter_size":"27B"}},{"name":"qwen-b"}]}' > "$S/resp_1"
resp_text "$S/resp_2" "hi from b"
start_mock
run_tc_stdin '/model\n2\nhello\n/exit\n'
stop_mock
check "picker: lists models" has "$T/out" ' 1) qwen-a'
check "picker: shows size" has "$T/out" '27B'
check "picker: switched" has "$T/out" 'switched to qwen-b (profile mock)'
check "picker: request uses new model" has "$T/log/req_2.json" '"model":"qwen-b"'

# 34. Anthropic-style listing (/v1/models with key) and /model <number> in -p mode
setup pickera
printf '200\nContent-Type: application/json\n\n{"data":[{"id":"claude-x","display_name":"Claude X"},{"id":"claude-y","display_name":"Claude Y"}]}' > "$S/resp_1"
start_mock "mock.require_key = 1"
run_tc -p "/model"
stop_mock
check "pickera: /v1/models with key" has "$T/log/req_1.head" 'x-api-key: test-key'
check "pickera: display names" has "$T/out" 'Claude Y'
check "pickera: hint in -p mode" has "$T/out" 'use /model <number>'

# 35. checkpoint after a (review) phase: work is held until confirm_plan; the plan stays fixed
setup checkpoint
mkdir -p "$T/work/plans"
printf '{"title":"C","phases":[{"key":"analysis","title":"Analysis","review":true},{"key":"implementation","title":"Impl"},{"key":"tests","title":"Tests"}],"steps":[{"id":1,"phase":"analysis","title":"Analyse","done_when":"read","status":"pending"},{"id":2,"phase":"implementation","title":"Code","done_when":"builds","status":"pending"},{"id":3,"phase":"tests","title":"Test","done_when":"pass","status":"pending"}]}' > "$T/work/plans/c.json"
resp_tool "$S/resp_1" u1 update_step '{"id":1,"status":"done","note":"parser lives in p.c"}'
resp_tool "$S/resp_2" u2 update_step '{"id":2,"status":"in_progress"}'
resp_tool "$S/resp_3" a1 add_step '{"after":2,"title":"Refactor p.c","done_when":"p.c split"}'
resp_tool "$S/resp_4" c1 confirm_plan '{"summary":"the plan still fits: p.c is small"}'
resp_tool "$S/resp_5" u3 update_step '{"id":2,"status":"done","note":"ok"}'
resp_tool "$S/resp_6" u5 update_step '{"id":3,"status":"done","note":"pass"}'
resp_text "$S/resp_7" "done"
start_mock "mode = auto"
run_tc_stdin '/plan resume c\n/exit\n'
stop_mock
check "checkpoint: started after analysis" has "$T/log/req_2.json" 'CHECKPOINT: phase'
check "checkpoint: findings in prompt" has "$T/log/req_2.json" '1. Analyse: parser lives in p.c'
check "checkpoint: next step held" has "$T/log/req_3.json" 'check the remaining steps against your findings first'
check "checkpoint: add_step refused" has "$T/log/req_4.json" 'the plan is approved and fixed'
check "checkpoint: confirmed" has "$T/log/req_5.json" 'Checkpoint confirmed'
check "checkpoint: plan unchanged" hasnt "$T/work/plans/c.json" 'Refactor p.c'
check "checkpoint: plan completes" has "$T/out" 'plan complete'
check "checkpoint: confirm_plan offered at the checkpoint" has "$T/log/req_2.json" '"name":"confirm_plan"'
check "checkpoint: tool list stable before it" has "$T/log/req_1.json" '"name":"confirm_plan"'

# 36. plan journal: actions logged automatically, notes kept, visible after /compact
setup journal
mkdir -p "$T/work/plans"
printf '{"title":"J","steps":[{"id":1,"title":"Make file","done_when":"a.txt","status":"in_progress"},{"id":2,"title":"Check","done_when":"ok","status":"pending"}]}' > "$T/work/plans/j.json"
resp_tool "$S/resp_1" w1 write_file '{"path":"a.txt","content":"x"}'
resp_tool "$S/resp_2" b1 bash '{"command":"cat a.txt"}'
resp_tool "$S/resp_3" n1 plan_note '{"text":"a.txt holds the config"}'
resp_tool "$S/resp_4" u1 update_step '{"id":1,"status":"done","note":"a.txt exists"}'
resp_text "$S/resp_5" "pausing"
resp_text "$S/resp_6" "SUMMARY"
resp_tool "$S/resp_7" u2 update_step '{"id":2,"status":"done","note":"ok"}'
resp_text "$S/resp_8" "done"
start_mock "mode = auto
goal_max_turns = 0"
run_tc_stdin '/plan resume j\n/compact\n/plan resume j\n/exit\n'
stop_mock
check "journal: write logged" has "$T/work/plans/j.json" '"log":"wrote a.txt\\nran `cat a.txt` -> exit 0"'
check "journal: note saved" has "$T/work/plans/j.json" '"notes":"\[step 1\] a.txt holds the config"'
check "journal: in prompt" has "$T/log/req_4.json" 'did: wrote a.txt; ran `cat a.txt` -> exit 0'
check "journal: survives compaction" has "$T/log/req_7.json" 'a.txt holds the config'
check "journal: md has log" has "$T/work/plans/j.md" '    - wrote a.txt'
check "journal: note tool offered" has "$T/log/req_1.json" '"name":"plan_note"'

# 37. GitHub tools and web_fetch against the mock (via --run-tool)
setup web
printf '200\nContent-Type: application/json\n\n{"total_count":1,"items":[{"path":"src/ssl.c","repository":{"full_name":"acme/tls"},"text_matches":[{"fragment":"br_sslio_init(&ioc, &sc.eng,\\n    low_read, NULL);"}]}]}' > "$S/resp_1"
printf '200\nContent-Type: application/json\n\n{"total_count":2,"items":[{"full_name":"antirez/linenoise","stargazers_count":3900,"language":"C","pushed_at":"2026-01-02T00:00:00Z","description":"A small readline replacement"}]}' > "$S/resp_2"
printf '200\nContent-Type: application/json\n\n[{"name":"src","type":"dir"},{"name":"README.md","type":"file","size":120}]' > "$S/resp_3"
printf '200\nContent-Type: application/json\n\n{"type":"file","size":24,"download_url":"https://raw.githubusercontent.com/acme/tls/main/README.md"}' > "$S/resp_4"
printf '200\nContent-Type: text/plain\n\n# TLS lib\nline two\n' > "$S/resp_5"
printf '302\nLocation: /docs/page\n\n' > "$S/resp_6"
printf '200\nContent-Type: text/html; charset=utf-8\n\n<html><head><title>Doc</title><script>var x=1;</script><style>p{}</style></head><body><h1>Hello &amp; welcome</h1><p>First&nbsp;para &lt;b&gt;</p><ul><li>one</li><li>two</li></ul><!-- c --></body></html>' > "$S/resp_7"
start_mock
B="http://127.0.0.1:$PORT"
(cd "$T/work" && GITHUB_TOKEN=tok123 TINYCODE_GITHUB_API=$B TINYCODE_GITHUB_RAW=$B "$TC" --run-tool github_search_code '{"query":"br_sslio_init","language":"c"}' > "$T/o1" 2>&1)
(cd "$T/work" && GITHUB_TOKEN=tok123 TINYCODE_GITHUB_API=$B "$TC" --run-tool github_search_repos '{"query":"readline"}' > "$T/o2" 2>&1)
(cd "$T/work" && GITHUB_TOKEN=tok123 TINYCODE_GITHUB_API=$B "$TC" --run-tool github_read '{"repo":"https://github.com/acme/tls.git","path":""}' > "$T/o3" 2>&1)
(cd "$T/work" && GITHUB_TOKEN=tok123 TINYCODE_GITHUB_API=$B TINYCODE_GITHUB_RAW=$B "$TC" --run-tool github_read '{"repo":"acme/tls","path":"README.md"}' > "$T/o4" 2>&1)
(cd "$T/work" && "$TC" --run-tool web_fetch "{\"url\":\"$B/start\"}" > "$T/o5" 2>&1)
(cd "$T/work" && env -i HOME="$T/home" PATH=/usr/bin:/bin "$TC" --run-tool github_search_code '{"query":"x"}' > "$T/o6" 2>&1)
stop_mock
check "web: code search query" has "$T/log/req_1.head" 'GET /search/code?per_page=10&q=br_sslio_init%20language%3Ac'
check "web: token sent" has "$T/log/req_1.head" 'Authorization: Bearer tok123'
check "web: text-match accept" has "$T/log/req_1.head" 'text-match'
check "web: code result" has "$T/o1" 'acme/tls  src/ssl.c'
check "web: fragment shown" has "$T/o1" '| br_sslio_init(&ioc'
check "web: repos result" has "$T/o2" 'antirez/linenoise'
check "web: repos sorted by stars" has "$T/log/req_2.head" 'sort=stars'
check "web: url normalized + dir list" has "$T/log/req_3.head" 'GET /repos/acme/tls/contents/ '
check "web: dir entries" has "$T/o3" 'src/'
check "web: raw download" has "$T/log/req_5.head" 'GET /acme/tls/main/README.md'
check "web: file numbered" has "$T/o4" '     2	line two'
check "web: redirect followed" has "$T/log/req_7.head" 'GET /docs/page'
check "web: html to text" has "$T/o5" '# Hello & welcome'
check "web: entities" has "$T/o5" 'First para <b>'
check "web: list items" has "$T/o5" '- two'
check "web: script removed" hasnt "$T/o5" 'var x'
check "web: final url shown" has "$T/o5" 'URL: http://127.0.0.1'
check "web: no token message" has "$T/o6" 'needs a GitHub token'

# 38. web tools are offered to the model, and can be switched off
setup webcfg
resp_text "$S/resp_1" "a"
resp_text "$S/resp_2" "b"
start_mock
run_tc -p "x"
cp "$T/log/req_1.json" "$T/r1"
echo "web_tools = off" >> "$T/cfg"
run_tc -p "y"
stop_mock
check "webcfg: tools offered" has "$T/r1" '"name":"github_search_code"'
check "webcfg: web_fetch offered" has "$T/r1" '"name":"web_fetch"'
check "webcfg: switched off" hasnt "$T/log/req_2.json" '"name":"web_fetch"'

# 39. the model chooses the plan type itself
setup ptype
resp_tool "$S/resp_1" p0 create_plan '{"title":"x","steps":[{"title":"a","done_when":"b"},{"title":"c","done_when":"d"}]}'
resp_tool "$S/resp_2" t1 choose_plan_type '{"type":"research","reason":"a question to answer"}'
resp_tool "$S/resp_3" p1 create_plan '{"title":"TLS libs","filename":"tls-libs","requirements":[{"id":"Q1","text":"Which TLS lib fits PPC?","acceptance":"a named library with reasons"}],"steps":[{"phase":"scope","title":"Scope","done_when":"written"},{"phase":"sources","title":"Find","done_when":"3 sources"},{"phase":"analysis","title":"Compare","done_when":"compared"},{"phase":"report","title":"Report","done_when":"REPORT.md"}]}'
resp_text "$S/resp_4" "saved"
start_mock
run_tc -p "/plan zjisti jakou TLS knihovnu pouzit na PowerPC"
stop_mock
check "ptype: catalogue offered" has "$T/log/req_1.json" '- bugfix: fix a bug'
check "ptype: choose tool offered" has "$T/log/req_1.json" '"name":"choose_plan_type"'
check "ptype: create without type refused" has "$T/log/req_2.json" 'Choose the plan type first'
check "ptype: research template shown" has "$T/log/req_3.json" 'plan type: research'
check "ptype: report path in template" has "$T/log/req_3.json" 'research/{plan}/REPORT.md'
check "ptype: plan saved with type" has "$T/work/plans/tls-libs.json" '"type":"research"'
check "ptype: md shows type" has "$T/work/plans/tls-libs.md" 'Type: research'
check "ptype: report doc linked" has "$T/work/plans/tls-libs.md" 'REPORT.md'

# 40. /plan bug: reproduce (must fail) -> root cause -> fix -> same repro passes -> regression -> review
setup bugfix
STEPS='"steps":[{"phase":"environment","title":"env","done_when":"ok"},{"phase":"reproduce","title":"Reproduce","done_when":"fails"},{"phase":"rootcause","title":"Root cause","done_when":"found"},{"phase":"fix","title":"Fix","done_when":"fixed"},{"phase":"verify","title":"Verify","done_when":"passes"},{"phase":"regression","title":"Regression test","done_when":"test"},{"phase":"review","title":"Review","done_when":"read"}]'
resp_tool "$S/resp_1" p1 create_plan "{\"title\":\"Missing file bug\",\"filename\":\"missing\",$STEPS}"
resp_tool "$S/resp_2" s1 update_step '{"id":1,"status":"done","note":"sh ok"}'
resp_tool "$S/resp_3" d1 write_file '{"path":"plans/missing.bug.md","content":"# Bug\n## Symptom\nfixed.txt is missing\n## Expected behaviour\nfile exists\n## Reproduction\ntest -f fixed.txt\n"}'
resp_tool "$S/resp_4" b1 bash '{"command":"test -f fixed.txt"}'
resp_tool "$S/resp_5" s2 update_step '{"id":2,"status":"done","note":"reproduced: exit 1"}'
resp_tool "$S/resp_6" d2 write_file '{"path":"plans/missing.rootcause.md","content":"# RC\n## Root cause\nnobody creates it\n## All occurrences\nonly here\n## Fix strategy\ncreate it\n"}'
resp_tool "$S/resp_7" s3 update_step '{"id":3,"status":"done","note":"never created"}'
resp_tool "$S/resp_8" c1 confirm_plan '{"summary":"plan holds"}'
resp_tool "$S/resp_9" w1 write_file '{"path":"fixed.txt","content":"ok"}'
resp_tool "$S/resp_10" s4 update_step '{"id":4,"status":"done","note":"created"}'
resp_tool "$S/resp_11" b2 bash '{"command":"true"}'
resp_tool "$S/resp_12" s5 update_step '{"id":5,"status":"done","note":"tests pass"}'
resp_tool "$S/resp_13" b3 bash '{"command":"test -f fixed.txt"}'
resp_tool "$S/resp_14" s5b update_step '{"id":5,"status":"done","note":"repro passes"}'
resp_tool "$S/resp_15" b4 bash '{"command":"true"}'
resp_tool "$S/resp_16" s6 update_step '{"id":6,"status":"done","note":"regression test runs"}'
resp_tool "$S/resp_17" s7 update_step '{"id":7,"status":"done","note":"reviewed"}'
resp_tool "$S/resp_18" r1 read_file '{"path":"fixed.txt"}'
resp_tool "$S/resp_19" s7b update_step '{"id":7,"status":"done","note":"fix is right"}'
resp_text "$S/resp_20" "fixed"
start_mock "mode = auto"
run_tc_stdin '/plan bug fixed.txt chybi\ny\n/exit\n'
stop_mock
check "bugfix: type from command" has "$T/out" 'plan type: bugfix'
check "bugfix: bug template used" has "$T/log/req_1.json" 'plan type: bugfix'
check "bugfix: no catalogue when type given" hasnt "$T/log/req_1.json" 'call choose_plan_type with the best'
check "bugfix: repro must fail hint" has "$T/log/req_3.json" 'reproduction that FAILS'
check "bugfix: repro saved" has "$T/work/plans/missing.json" '"repro":"test -f fixed.txt"'
check "bugfix: rootcause checkpoint" has "$T/log/req_8.json" 'CHECKPOINT'
check "bugfix: repro must pass again" has "$T/log/req_13.json" 'exactly `test -f fixed.txt`'
check "bugfix: review must read fix" has "$T/log/req_18.json" 'read_file these changed files first: fixed.txt'
check "bugfix: complete" has "$T/out" 'plan complete'
check "bugfix: type in json" has "$T/work/plans/missing.json" '"type":"bugfix"'

# 40b. /plan task: check -> do -> confirm (confirm needs a successful command)
setup ptask
STEPS='"steps":[{"phase":"check","title":"Check","detail":"ls","done_when":"seen"},{"phase":"do","title":"Create","detail":"write a.txt","done_when":"a.txt exists"},{"phase":"confirm","title":"Confirm","detail":"test -f a.txt","done_when":"exit 0"}]'
resp_tool "$S/resp_1" p1 create_plan "{\"title\":\"Make a.txt\",\"filename\":\"mk\",$STEPS}"
resp_tool "$S/resp_2" b1 bash '{"command":"ls"}'
resp_tool "$S/resp_3" s1 update_step '{"id":1,"status":"done","note":"empty dir"}'
resp_tool "$S/resp_4" w1 write_file '{"path":"a.txt","content":"x"}'
resp_tool "$S/resp_5" s2 update_step '{"id":2,"status":"done","note":"written"}'
resp_tool "$S/resp_6" s3 update_step '{"id":3,"status":"done","note":"looks fine"}'
resp_tool "$S/resp_7" b2 bash '{"command":"test -f a.txt"}'
resp_tool "$S/resp_8" s3b update_step '{"id":3,"status":"done","note":"exit 0"}'
resp_text "$S/resp_9" "done"
start_mock "mode = auto"
run_tc_stdin '/plan task vytvor a.txt\ny\n/exit\n'
stop_mock
check "ptask: type from command" has "$T/out" 'plan type: task'
check "ptask: task template used" has "$T/log/req_1.json" 'plan type: task'
check "ptask: no requirements needed" hasnt "$T/log/req_2.json" 'Missing'
check "ptask: confirm needs a command" has "$T/log/req_7.json" 'needs a successful command'
check "ptask: complete" has "$T/out" 'plan complete'
check "ptask: type in json" has "$T/work/plans/mk.json" '"type":"task"'

# 41. download saves the file unchanged
setup download
printf '200\nContent-Type: application/octet-stream\n\nBINARY\001\002DATA' > "$S/resp_1"
start_mock
(cd "$T/work" && "$TC" --run-tool download "{\"url\":\"http://127.0.0.1:$PORT/f.bin\",\"path\":\"research/x/sources/f.bin\"}" > "$T/o" 2>&1)
stop_mock
check "download: saved" [ -f "$T/work/research/x/sources/f.bin" ]
check "download: bytes intact" [ "$(wc -c < "$T/work/research/x/sources/f.bin" | tr -d ' ')" = 12 ]
check "download: message" has "$T/o" 'Saved research/x/sources/f.bin (12 bytes'

# 42. /plan types lists the catalogue
setup ptypes
start_mock
run_tc -p "/plan types"
stop_mock
check "ptypes: research listed" has "$T/out" '- research:'
check "ptypes: refactor listed" has "$T/out" '- refactor:'
check "ptypes: task listed" has "$T/out" '- task: a concrete operational task'

# 43. small-model helpers: think=auto, phase tool groups, step_context=fresh, repo map
setup smallm
mkdir -p "$T/work/plans" "$T/work/src"
printf 'int helper(void)\n{\n    return 1;\n}\n' > "$T/work/src/main.c"
printf '{"title":"S","task":"small model task","type":"feature","phases":[{"key":"environment","title":"Environment check","desc":"x","tools":"read,bash"},{"key":"impl","title":"Implementation","desc":"y","tools":"read,write,bash"}],"steps":[{"id":1,"phase":"environment","title":"Check","done_when":"cc runs","status":"pending"},{"id":2,"phase":"impl","title":"Write","done_when":"a.txt exists","status":"pending"}]}' > "$T/work/plans/s.json"
resp_tool "$S/resp_1" b1 bash '{"command":"echo checked"}'
resp_tool "$S/resp_2" g1 web_fetch '{"url":"http://example.invalid/"}'
resp_tool "$S/resp_3" u1 update_step '{"id":1,"status":"done","note":"cc ok"}'
resp_tool "$S/resp_4" w1 write_file '{"path":"a.txt","content":"x"}'
resp_tool "$S/resp_5" u2 update_step '{"id":2,"status":"done","note":"a.txt written"}'
resp_text "$S/resp_6" "finished"
start_mock "mode = auto
mock.think = auto
step_context = fresh"
run_tc -p "/plan resume s"
stop_mock
toolsof() { sed -n 's/.*"tools":\(.*\),"messages":.*/\1/p' "$T/log/req_$1.json"; }
check "smallm: tool list stable across phases" [ "$(toolsof 1)" = "$(toolsof 4)" ]
check "smallm: phase tools: write_file still listed" has "$T/log/req_1.json" '"name":"write_file"'
check "smallm: phase tools: bash offered" has "$T/log/req_1.json" '"name":"bash"'
check "smallm: phase tools: plan tools kept" has "$T/log/req_1.json" '"name":"update_step"'
check "smallm: think on at turn start" has "$T/log/req_1.json" '"thinking":{"type":"enabled"'
check "smallm: think off after a routine tool" has "$T/log/req_2.json" '"thinking":{"type":"disabled"}'
check "smallm: tool outside phase refused" has "$T/log/req_3.json" 'not available in the current plan phase'
check "smallm: think on after a tool error" has "$T/log/req_3.json" '"thinking":{"type":"enabled"'
check "smallm: context reset after step" has "$T/log/req_4.json" 'plan step 1 is finished'
check "smallm: history cleared" hasnt "$T/log/req_4.json" '"tool_use"'
check "smallm: journal kept" has "$T/log/req_4.json" 'cc ok'
check "smallm: next phase tools" has "$T/log/req_4.json" '"name":"write_file"'
check "smallm: think on for a new step" has "$T/log/req_4.json" '"thinking":{"type":"enabled"'
check "smallm: plan completes" has "$T/err" 'plan complete'
check "smallm: reset notice" has "$T/err" 'context cleared'
check "smallm: repo map in system prompt" has "$T/log/req_1.json" 'src/main.c: helper'
check "smallm: repo map stable" [ "$(sed -n 's/.*"system":\(.*\),"tools":.*/\1/p' "$T/log/req_1.json")" = "$(sed -n 's/.*"system":\(.*\),"tools":.*/\1/p' "$T/log/req_2.json")" ]

# 44. max_turns counts only rounds without progress; identical calls are flagged
setup progress
for i in 1 2 3 4 5; do resp_tool "$S/resp_$i" w$i write_file "{\"path\":\"f$i.txt\",\"content\":\"$i\"}"; done
resp_text "$S/resp_6" "all written"
start_mock "mode = auto
max_turns = 3"
run_tc -p "write five files"
stop_mock
check "progress: not stopped while making progress" has "$T/out" 'all written'
check "progress: all files" [ -f "$T/work/f5.txt" ]
check "progress: no stop notice" hasnt "$T/err" 'tool rounds'

setup idle
printf 'x\n' > "$T/work/r.txt"
for i in 1 2 3 4 5; do resp_tool "$S/resp_$i" r$i grep "{\"pattern\":\"p$i\"}"; done
resp_text "$S/resp_6" "never reached"
start_mock "mode = auto
max_turns = 3"
run_tc -p "look around"
stop_mock
check "idle: stopped without progress" has "$T/err" 'no progress in 3 tool rounds'
check "idle: stopped after 3 requests" [ ! -f "$T/log/req_4.json" ]

setup repeat
printf 'x\n' > "$T/work/r.txt"
for i in 1 2 3; do resp_tool "$S/resp_$i" r$i read_file '{"path":"r.txt"}'; done
resp_text "$S/resp_4" "ok"
start_mock "mode = auto"
run_tc -p "read it"
stop_mock
check "repeat: reminder after 3 identical calls" has "$T/log/req_4.json" 'identical input 3 times'
check "repeat: none before" hasnt "$T/log/req_3.json" 'identical input'

# 45. web_search: DuckDuckGo html results, ads skipped, captcha -> lite fallback
setup wsearch
cat > "$S/resp_1" <<'EOF2'
200
Content-Type: text/html

<div class="result result--ad"><h2 class="result__title"><a rel="nofollow" class="result__a" href="https://duckduckgo.com/y.js?ad_provider=x&amp;u=1">Buy stuff</a></h2></div>
<div class="result results_links"><h2 class="result__title">
<a rel="nofollow" class="result__a" href="//duckduckgo.com/l/?uddg=https%3A%2F%2Fwww.sqlite.org%2Fwal.html&amp;rut=abc">Write-Ahead Logging &amp; SQLite</a></h2>
<a class="result__snippet" href="//duckduckgo.com/l/?uddg=x"><b>WAL</b> mode   is
 faster</a></div>
<div class="result results_links"><h2 class="result__title"><a rel="nofollow" class="result__a" href="//duckduckgo.com/l/?uddg=https%3A%2F%2Fexample.org%2Fa%3Fb%3D1&amp;rut=d">Second</a></h2></div>
EOF2
start_mock
(cd "$T/work" && TINYCODE_DDG_HTML="http://127.0.0.1:$PORT/html/" "$TC" --run-tool web_search '{"query":"sqlite wal mode"}' > "$T/o" 2>&1)
stop_mock
check "wsearch: query posted" has "$T/log/req_1.json" 'q=sqlite'
check "wsearch: ad skipped" hasnt "$T/o" 'Buy stuff'
check "wsearch: first result" has "$T/o" '1. Write-Ahead Logging & SQLite'
check "wsearch: url unwrapped" has "$T/o" 'https://www.sqlite.org/wal.html'
check "wsearch: snippet cleaned" has "$T/o" 'WAL mode is faster'
check "wsearch: query string decoded" has "$T/o" 'https://example.org/a?b=1'
check "wsearch: count line" has "$T/o" '2 results from DuckDuckGo'

setup wslite
printf '202\nContent-Type: text/html\n\n<div class="anomaly-modal">captcha</div>' > "$S/resp_1"
cat > "$S/resp_2" <<'EOF2'
200
Content-Type: text/html

<tr><td><a rel="nofollow" href="//duckduckgo.com/l/?uddg=https%3A%2F%2Flite.example%2F&amp;rut=1" class='result-link'>Lite result</a></td></tr>
<tr><td class='result-snippet'>
   lite <b>snippet</b>
</td></tr>
EOF2
start_mock
(cd "$T/work" && TINYCODE_DDG_HTML="http://127.0.0.1:$PORT/html/" TINYCODE_DDG_LITE="http://127.0.0.1:$PORT/lite/" "$TC" --run-tool web_search '{"query":"x"}' > "$T/o" 2>&1)
stop_mock
check "wslite: fell back to lite" has "$T/o" '1. Lite result'
check "wslite: lite url" has "$T/o" 'https://lite.example/'
check "wslite: lite snippet" has "$T/o" 'lite snippet'

setup wsblock
printf '202\nContent-Type: text/html\n\n<div class="anomaly-modal">captcha</div>' > "$S/resp_1"
printf '202\nContent-Type: text/html\n\n<div class="anomaly-modal">captcha</div>' > "$S/resp_2"
start_mock
(cd "$T/work" && TINYCODE_DDG_HTML="http://127.0.0.1:$PORT/html/" TINYCODE_DDG_LITE="http://127.0.0.1:$PORT/lite/" "$TC" --run-tool web_search '{"query":"x"}' > "$T/o" 2>&1)
stop_mock
check "wsblock: rate limit explained" has "$T/o" 'rate limiting automated searches'

# 46. phase_tools = hide lists only the phase's tool groups
setup ptoolshide
mkdir -p "$T/work/plans"
printf '{"title":"S","task":"t","type":"feature","phases":[{"key":"environment","title":"Environment check","desc":"x","tools":"read,bash"}],"steps":[{"id":1,"phase":"environment","title":"Check","done_when":"ok","status":"pending"}]}' > "$T/work/plans/s.json"
resp_tool "$S/resp_1" u1 update_step '{"id":1,"status":"done","note":"ok"}'
resp_text "$S/resp_2" "done"
start_mock "mode = auto
phase_tools = hide"
run_tc -p "/plan resume s"
stop_mock
check "ptoolshide: write_file hidden" hasnt "$T/log/req_1.json" '"name":"write_file"'
check "ptoolshide: bash listed" has "$T/log/req_1.json" '"name":"bash"'
check "ptoolshide: confirm_plan hidden" hasnt "$T/log/req_1.json" '"name":"confirm_plan"'

# 47. speed / prompt-cache statistics in /context and /cost
setup speed
resp_tool "$S/resp_1" b1 bash '{"command":"echo hi"}'
resp_text "$S/resp_2" "ok"
start_mock "mode = auto"
run_tc_stdin 'run echo\n/context\n/cost\n/exit\n'
stop_mock
check "speed: prefill in /context" has "$T/out" 'prefill:      last [0-9.]*s, average'
check "speed: generation rate" has "$T/out" 'generation:   last'
check "speed: cache prefix of last request" has "$T/out" 'prompt cache: last request same prefix [0-9.]*% - only new messages appended (from messages\[1\])'
check "speed: full prefill counter" has "$T/out" 'full prefills (system prompt or tools changed): 0 of 2'
check "speed: /cost line" has "$T/out" 'speed: prefill average'

# 48. server cache lost: unchanged prompt but a prefill as slow as the full one
setup cachelost
bigstart() { ev message_start '{"type":"message_start","message":{"id":"m","usage":{"input_tokens":20000,"output_tokens":5}}}'; }
{ sse_head "X-Mock-Delay: 2500"; echo; bigstart; tool_block 0 b1 bash '{"command":"echo hi"}'; msg_end tool_use; } > "$S/resp_1"
{ sse_head "X-Mock-Delay: 2500"; echo; bigstart; text_block 0 "done"; msg_end end_turn; } > "$S/resp_2"
start_mock "mode = auto"
run_tc_stdin 'run echo\n/context\n/exit\n'
stop_mock
check "cachelost: counted" has "$T/out" 'server cache lost (prompt unchanged, yet recomputed): 1'
check "cachelost: prefill speed measured" has "$T/out" 'prefill speed up to [0-9]* tok/s'

# 49. web_fetch converts a PDF to text
setup webpdf
python3 - "$S/resp_1" <<'EOF2'
import sys
content=b"BT /F1 12 Tf 72 720 Td (Hello PDF world) Tj ET"
objs=[b"<< /Type /Catalog /Pages 2 0 R >>",b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
 b"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Contents 4 0 R /Resources << /Font << /F1 5 0 R >> >> >>",
 b"<< /Length %d >>\nstream\n"%len(content)+content+b"\nendstream",
 b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>"]
pdf=b"%PDF-1.4\n"
for i,o in enumerate(objs): pdf+=b"%d 0 obj\n"%(i+1)+o+b"\nendobj\n"
pdf+=b"trailer\n<< /Root 1 0 R >>\n%%EOF\n"
open(sys.argv[1],"wb").write(b"200\nContent-Type: application/pdf\n\n"+pdf)
EOF2
start_mock
(cd "$T/work" && "$TC" --run-tool web_fetch "{\"url\":\"http://127.0.0.1:$PORT/doc.pdf\"}" > "$T/o" 2>&1)
stop_mock
check "webpdf: recognized" has "$T/o" 'PDF, 1 pages'
check "webpdf: text extracted" has "$T/o" 'Hello PDF world'

# 50. workspace (trusted folder): free hand inside, outside still needs approval
setup wspace
mkdir -p "$T/home/.tinycode"
(cd "$T/work" && pwd -P) > "$T/home/.tinycode/trusted"
resp_tool "$S/resp_1" w1 write_file '{"path":"src/in.txt","content":"x"}'
resp_tool "$S/resp_2" w2 write_file "{\"path\":\"$T/outside.txt\",\"content\":\"x\"}"
resp_tool "$S/resp_3" b1 bash '{"command":"echo tmp=$TMPDIR; echo hi > /tmp/tc_e2e_never"}'
resp_tool "$S/resp_4" b2 bash '{"command":"echo tmp=$TMPDIR"}'
resp_text "$S/resp_5" "done"
start_mock
run_tc -p "work"
stop_mock
check "wspace: write inside allowed" [ -f "$T/work/src/in.txt" ]
check "wspace: write outside denied" [ ! -f "$T/outside.txt" ]
check "wspace: outside reason" has "$T/log/req_3.json" 'outside the workspace'
check "wspace: risky bash denied" has "$T/log/req_4.json" 'touches /tmp/tc_e2e_never outside the workspace'
check "wspace: TMPDIR inside" has "$T/log/req_5.json" 'tmp=[^ ]*/work/.tinycode/tmp'
check "wspace: prompt tells the model" has "$T/log/req_1.json" '<workspace>'
check "wspace: tmp rule in prompt" has "$T/log/req_1.json" 'never /tmp'

setup wsnot
resp_tool "$S/resp_1" w1 write_file '{"path":"in.txt","content":"x"}'
resp_text "$S/resp_2" "done"
start_mock
run_tc -p "work"
stop_mock
check "wsnot: untrusted folder needs approval" [ ! -f "$T/work/in.txt" ]
check "wsnot: no workspace section" hasnt "$T/log/req_1.json" '<workspace>'

T=
[ -n "$KEEP" ] || rm -rf "$ROOT"
echo "e2e tests: $PASS passed, $FAIL failed"
[ "$FAIL" = 0 ]
