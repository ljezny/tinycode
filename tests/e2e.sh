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

# 18. /plan in -p mode: structured plan saved as JSON + Markdown, not executed
setup plan
freeform
resp_tool "$S/resp_1" p1 create_plan "{\"title\":\"Tetris in C\",\"filename\":\"tetris-in-c\",\"steps\":$STEPS}"
resp_text "$S/resp_2" "Plan saved."
start_mock
run_tc -p "/plan naprogramuj tetris"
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
check "plan: not executed non-interactively" has "$T/log/req_2.json" 'it is not executed now'
check "plan: checklist shown" has "$T/err" 'Tetris in C  \[0/2\]'

# 19. create_plan is validated (missing done_when -> error, model fixes it)
setup planval
freeform
resp_tool "$S/resp_1" p1 create_plan '{"title":"X","steps":[{"title":"a","done_when":"ok"},{"title":"b"}]}'
resp_tool "$S/resp_2" p2 create_plan '{"title":"X","steps":[{"title":"a","done_when":"ok"},{"title":"b","done_when":"ok2"}]}'
resp_text "$S/resp_3" "saved"
start_mock
run_tc -p "/plan x"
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
run_tc_stdin '/plan make files\ny\n/todo\n/exit\n'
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
check "planok: /todo shows checklist" has "$T/out" 'done when: a.txt exists'

# 21. done without evidence is rejected; model stops early -> tinycode nudges it on
setup plannudge
mkdir -p "$T/work/plans"
printf '{"title":"P","task":"t","steps":[{"id":1,"title":"First","detail":"","done_when":"f exists","status":"pending","note":""},{"id":2,"title":"Second","detail":"","done_when":"g exists","status":"pending","note":""}]}' > "$T/work/plans/p.json"
resp_tool "$S/resp_1" u1 update_step '{"id":1,"status":"done"}'
resp_text "$S/resp_2" "I will continue later."
resp_tool "$S/resp_3" u2 update_step '{"id":1,"status":"done","note":"f created"}'
resp_tool "$S/resp_4" u3 update_step '{"id":2,"status":"skipped","note":"not needed"}'
resp_text "$S/resp_5" "finished"
start_mock "mode = auto"
run_tc -p "/plan resume"
stop_mock
check "plannudge: evidence required" has "$T/log/req_2.json" 'give evidence in'
check "plannudge: continuation nudge" has "$T/log/req_3.json" 'Continue executing the plan'
check "plannudge: finished" has "$T/err" 'plan complete'
check "plannudge: skipped saved" has "$T/work/plans/p.md" '\[-\] \*\*2. Second'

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
run_tc_stdin '/plan do x\nn\nmake it shorter\nn\n\n/exit\n'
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
check "todo: template created" [ -f "$T/home/.tinycode/plan-template.md" ]
check "todo: template content" has "$T/out" 'Environment check'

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
run_tc_stdin '/plan do x\nano\n/exit\n'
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
run_tc -p "/plan dice"
stop_mock
check "planhead: named from title" [ -f "$T/work/plans/dice-stl-generator.json" ]

# 30. default template: phases are enforced and shown
setup phases
resp_tool "$S/resp_1" p1 create_plan '{"title":"Tetris","steps":[{"phase":"environment","title":"Check cc","done_when":"cc works"},{"phase":"implementation","title":"Code","done_when":"builds"}]}'
FULL='{"title":"Tetris","filename":"tetris","steps":[{"phase":"environment","title":"Check cc","done_when":"cc works"},{"phase":"analysis","title":"Look at dir","done_when":"listed"},{"phase":"design","title":"Pick files","done_when":"decided"},{"phase":"implementation","title":"Code","done_when":"compiles"},{"phase":"build","title":"make","done_when":"make ok"},{"phase":"tests","title":"Tests","done_when":"tests pass"},{"phase":"docs","title":"README","done_when":"README exists"}]}'
resp_tool "$S/resp_2" p2 create_plan "$FULL"
resp_text "$S/resp_3" "saved"
start_mock
run_tc -p "/plan tetris"
stop_mock
check "phases: template phases in prompt" has "$T/log/req_1.json" 'analysis: Analysis of the current state'
check "phases: missing phase rejected" has "$T/log/req_2.json" 'no step for the required phase \\"analysis\\"'
check "phases: plan saved" [ -f "$T/work/plans/tetris.json" ]
check "phases: md grouped by phase" has "$T/work/plans/tetris.md" '## Solution design'
check "phases: json keeps phase" has "$T/work/plans/tetris.json" '"phase":"build"'
check "phases: checklist grouped" has "$T/err" 'Analysis of the current state'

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

T=
rm -rf "$ROOT"
echo "e2e tests: $PASS passed, $FAIL failed"
[ "$FAIL" = 0 ]
