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
plan_ask = 1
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

# 4b. history tidy: old reads of a changed file, written content and repeated command output
#     leave the conversation; tool results follow the context size
setup tidy
i=1; while [ $i -le 400 ]; do printf 'line%03d marker text of the big file\n' $i; i=$((i + 1)); done > "$T/work/big.txt"
BODY=$(i=1; while [ $i -le 30 ]; do printf 'filler-line-%02d of the new file\\n' $i; i=$((i + 1)); done)
resp_tool "$S/resp_1" t1 read_file '{"path":"big.txt"}'
resp_tool "$S/resp_2" t2 edit_file '{"path":"big.txt","old_string":"line003 marker","new_string":"LINE003 marker"}'
resp_tool "$S/resp_3" t3 write_file "{\"path\":\"new.txt\",\"content\":\"$BODY\"}"
resp_tool "$S/resp_4" t4 bash '{"command":"head -40 big.txt"}'
resp_tool "$S/resp_5" t5 bash '{"command":"head -40 big.txt"}'
resp_text "$S/resp_6" "Tidy done."
# the history is tidied in one batch, once the context is filling up (here: after resp_5)
sed 's/"input_tokens":100/"input_tokens":21000/' "$S/resp_5" > "$S/resp_5.new" && mv "$S/resp_5.new" "$S/resp_5"
start_mock "mock.context_limit = 32768"
run_tc --mode auto -p "go"
stop_mock
check "tidy: exit 0" [ "$RC" = 0 ]
check "tidy: read sent first" has "$T/log/req_2.json" 'line200 marker'
check "tidy: read follows the context size" has "$T/log/req_2.json" 'use offset=257 to continue'
check "tidy: read stops at the limit" hasnt "$T/log/req_2.json" 'line300 marker'
check "tidy: edit shows the place" has "$T/log/req_3.json" '3\\tLINE003 marker'
check "tidy: nothing dropped while the context is small" has "$T/log/req_5.json" 'line200 marker'
check "tidy: stale read dropped" hasnt "$T/log/req_6.json" 'line200 marker'
check "tidy: stale read note" has "$T/log/req_6.json" 'the file was changed after this read'
check "tidy: file written whole" has "$T/work/new.txt" 'filler-line-30'
check "tidy: written content dropped" hasnt "$T/log/req_6.json" 'filler-line-30'
check "tidy: written content note" has "$T/log/req_6.json" 'bytes were written to the file'
check "tidy: command output kept" has "$T/log/req_5.json" 'line040 marker'
check "tidy: older output dropped" has "$T/log/req_6.json" 'the same command was run again later'
check "tidy: newest output kept once" [ "$(grep -o 'line040 marker' "$T/log/req_6.json" | wc -l | tr -d ' ')" = 1 ]

# 4b2. a full context: tidying alone is enough, no compaction
setup tidyfit
i=1; while [ $i -le 400 ]; do printf 'line%03d marker text of the big file\n' $i; i=$((i + 1)); done > "$T/work/big.txt"
resp_tool "$S/resp_1" t1 read_file '{"path":"big.txt"}'
resp_tool "$S/resp_2" t2 read_file '{"path":"big.txt","offset":257,"limit":144}'
resp_tool "$S/resp_3" t3 edit_file '{"path":"big.txt","old_string":"line003 marker","new_string":"LINE003 marker"}'
resp_tool "$S/resp_4" t4 bash '{"command":"echo hi"}'
resp_text "$S/resp_5" "Fit done."
sed 's/"input_tokens":100/"input_tokens":26500/' "$S/resp_4" > "$S/resp_4.new" && mv "$S/resp_4.new" "$S/resp_4"
start_mock "mock.context_limit = 32768"
run_tc --mode auto -p "go"
stop_mock
check "tidyfit: exit 0" [ "$RC" = 0 ]
check "tidyfit: stale reads dropped at the threshold" hasnt "$T/log/req_5.json" 'line200 marker'
check "tidyfit: no compaction" hasnt "$T/log/req_5.json" 'Summarize this conversation'
check "tidyfit: said so" has "$T/err" 'no compaction needed'
check "tidyfit: answer" has "$T/out" 'Fit done.'

# 4b3. after a compaction the places worked on last come back with the summary
setup places
i=1; while [ $i -le 300 ]; do printf 'line%03d of the source\n' $i; i=$((i + 1)); done > "$T/work/src.txt"
resp_tool "$S/resp_1" t1 read_file '{"path":"src.txt","offset":20,"limit":10}'
resp_tool "$S/resp_2" t2 edit_file '{"path":"src.txt","old_string":"line150 of","new_string":"LINE150 of"}'
resp_tool "$S/resp_3" t3 bash '{"command":"echo hi"}'
resp_text "$S/resp_4" "SUMMARY-PLACES"
resp_text "$S/resp_5" "Places done."
sed 's/"input_tokens":100/"input_tokens":28000/' "$S/resp_3" > "$S/resp_3.new" && mv "$S/resp_3.new" "$S/resp_3"
start_mock "mock.context_limit = 32768"
run_tc --mode auto -p "go"
stop_mock
check "places: exit 0" [ "$RC" = 0 ]
check "places: compacted" has "$T/log/req_4.json" 'Summarize this conversation'
check "places: summary carried on" has "$T/log/req_5.json" 'SUMMARY-PLACES'
check "places: working places attached" has "$T/log/req_5.json" 'The places you worked on last'
check "places: the edited place, as it is now" has "$T/log/req_5.json" 'src.txt, lines 127-173'
check "places: with the new text" has "$T/log/req_5.json" '150\\tLINE150 of the source'
check "places: the earlier read too" has "$T/log/req_5.json" 'src.txt, lines 20-29'
check "places: answer" has "$T/out" 'Places done.'

# 4b4. think = auto: a long conversation keeps its thinking mode (a switch costs the cache)
setup thinkkeep
resp_tool "$S/resp_1" t1 bash '{"command":"echo hi"}'
resp_tool "$S/resp_2" t2 read_file '{"path":"missing.txt"}'
resp_text "$S/resp_3" "Keep done."
sed 's/"input_tokens":100/"input_tokens":20000/' "$S/resp_2" > "$S/resp_2.new" && mv "$S/resp_2.new" "$S/resp_2"
start_mock "mock.context_limit = 32768
mock.think = auto"
run_tc --mode auto -p "go"
stop_mock
check "thinkkeep: on at the start" has "$T/log/req_1.json" '"thinking":{"type":"enabled"'
check "thinkkeep: off after a routine tool" has "$T/log/req_2.json" '"thinking":{"type":"disabled"}'
check "thinkkeep: on again after an error, also in a long conversation" has "$T/log/req_3.json" '"thinking":{"type":"enabled"'
check "thinkkeep: switch named in the request line" has "$T/err" 'thinking switched'

# 4b2. compaction does not deliberate
setup thinkcompact
resp_tool "$S/resp_1" t1 bash '{"command":"echo hi"}'
resp_text "$S/resp_2" "Done."
resp_text "$S/resp_3" "Summary: said hi."
start_mock "mock.think = auto"
run_tc_stdin 'go\n/compact\n/exit\n' --mode auto
stop_mock
check "thinkcompact: off after the tool" has "$T/log/req_2.json" '"thinking":{"type":"disabled"}'
check "thinkcompact: compaction sent without thinking" has "$T/log/req_3.json" '"thinking":{"type":"disabled"}'
check "thinkcompact: it is the compaction request" has "$T/log/req_3.json" 'ummar'
check "thinkcompact: short summary asked for" has "$T/log/req_3.json" 'At most 400 words'
check "thinkcompact: output capped" has "$T/log/req_3.json" '"max_tokens":1600'

# 4b3. a project whose self-test already reports R1-R4: a new plan numbers its
# requirements after them, so an id never has two meanings
setup idbase
printf 'echo "R1 PASS"\necho "R4 PASS"\necho "XR9 PASS"\n' > "$T/work/selftest.sh"
printf 'It prints R7 PASS.\n' > "$T/work/NOTES.md"
resp_tool "$S/resp_1" q1 answer '{"title":"Calc","requirements":[{"text":"adds two numbers","acceptance":"./calc 2 + 3 prints 5"},{"text":"subtracts","acceptance":"./calc 5 - 3 prints 2"}]}'
start_mock
run_tc -p "/plan feature a calculator"
stop_mock
check "idbase: said so" has "$T/err" 'go on from R5'
check "idbase: requirements numbered after the old ones" has "$T/log/req_2.json" 'R5: adds two numbers'
check "idbase: ...and on" has "$T/log/req_2.json" 'R6: subtracts'
check "idbase: no R1 for the new plan" hasnt "$T/log/req_2.json" 'R1: adds'

# 4b4. half of the context used: a read comes back with a reminder, once per response
setup ctxnote
echo one > "$T/work/a.txt"; echo two > "$T/work/b.txt"
resp_tool "$S/resp_1" t1 read_file '{"path":"a.txt"}'
resp_tool "$S/resp_2" t2 read_file '{"path":"b.txt"}'
sed 's/"input_tokens":100/"input_tokens":20000/' "$S/resp_2" > "$S/resp_2.new" && mv "$S/resp_2.new" "$S/resp_2"
resp_text "$S/resp_3" "Read both."
start_mock "mock.context_limit = 32768"
run_tc --mode auto -p "go"
stop_mock
check "ctxnote: no reminder while there is room" hasnt "$T/log/req_2.json" 'tokens left before it is compacted'
check "ctxnote: reminder with the read" has "$T/log/req_3.json" '% full, about'
check "ctxnote: says to act" has "$T/log/req_3.json" 'read only what you still need, then act'

# 4b5. a change that failed is repeated before the context is compacted
setup holdcompact
echo "alpha" > "$T/work/a.txt"
resp_tool "$S/resp_1" e1 edit_file '{"path":"a.txt","old_string":"beta","new_string":"gamma"}'
sed 's/"input_tokens":100/"input_tokens":27000/' "$S/resp_1" > "$S/resp_1.new" && mv "$S/resp_1.new" "$S/resp_1"
resp_tool "$S/resp_2" e2 edit_file '{"path":"a.txt","old_string":"alpha","new_string":"gamma"}'
sed 's/"input_tokens":100/"input_tokens":27000/' "$S/resp_2" > "$S/resp_2.new" && mv "$S/resp_2.new" "$S/resp_2"
resp_text "$S/resp_3" "SUMMARY-HELD"
resp_text "$S/resp_4" "Done."
start_mock "mock.context_limit = 32768"
run_tc --mode auto -p "go"
stop_mock
check "holdcompact: said so" has "$T/err" 'the last change failed: it is repeated first'
check "holdcompact: no compaction right after the failure" hasnt "$T/log/req_2.json" 'Summarize this conversation'
check "holdcompact: the change repeated" has "$T/work/a.txt" 'gamma'
check "holdcompact: compacted after it" has "$T/log/req_3.json" 'Summarize this conversation'

# 4c. a long source file is read as an outline, one definition by name
setup outline
{ printf 'final class Player {\n    func load() {\n        work()\n    }\n'
  i=1; while [ $i -le 200 ]; do printf '    // filler %03d\n' $i; i=$((i + 1)); done
  printf '    func play() {\n        sound()\n    }\n}\n'; } > "$T/work/P.swift"
resp_tool "$S/resp_1" t1 read_file '{"path":"P.swift"}'
resp_tool "$S/resp_2" t2 read_file '{"path":"P.swift","symbol":"play"}'
resp_text "$S/resp_3" "Outline done."
start_mock "mock.context_limit = 32768"
run_tc --mode auto -p "go"
stop_mock
check "outline: exit 0" [ "$RC" = 0 ]
check "outline: definitions listed with their lines" has "$T/log/req_2.json" '205-207\\t    func play() {'
check "outline: the rest is not sent" hasnt "$T/log/req_2.json" 'filler 150'
check "outline: says that no code is shown" has "$T/log/req_2.json" 'None of the code is shown'
check "outline: definition by name" has "$T/log/req_3.json" 'sound()'
check "outline: only that definition" hasnt "$T/log/req_3.json" 'filler 150'

# 4d. planning has a lookup budget: it organises the work, it does not do it
setup planlook
echo "x" > "$T/work/a.txt"
mkdir -p "$T/work/.tinycode/plan-templates"
printf '## Phases\n- prep: Preparation - tools\n- analysis: Analysis - look (doc analysis: Current state)\n- design: Design - decide\n- iterations: Iterations - work (iterative)\n- verification: Verification - check (verify)\n' > "$T/work/.tinycode/plan-templates/feature.md"
resp_tool "$S/resp_1" p1 answer '{"title":"Look","requirements":[{"text":"it plays","acceptance":"./play prints ok"}]}'
resp_tool "$S/resp_2" t1 read_file '{"path":"a.txt"}'
resp_tool "$S/resp_3" t2 read_file '{"path":"a.txt","limit":5}'
resp_tool "$S/resp_4" p2 answer '{"build":"true","test":"true"}'
resp_tool "$S/resp_5" p3 answer '{"iterations":[{"title":"Play","covers":["r1"]}]}'
resp_tool "$S/resp_6" p4 answer '{"prep":{"detail":"cc","done_when":"cc works"},"analysis":[{"title":"Look","detail":"look","done_when":"seen"},{"title":"More","detail":"again","done_when":"seen twice"}],"design":"[{\"detail\":\"pick\",\"done_when\":\"picked\"}]"}'
start_mock "plan_budget = 1"
run_tc --mode auto -p "/plan feature it should play"
stop_mock
check "planlook: told to plan, not to solve" has "$T/log/req_1.json" 'Do not solve the task'
check "planlook: only the form is offered" hasnt "$T/log/req_1.json" '"name":"read_file"'
check "planlook: one question, fresh context" hasnt "$T/log/req_2.json" 'Write down the requirements'
check "planlook: earlier answers carried on" has "$T/log/req_2.json" 'R1: it plays'
check "planlook: lookups offered for the commands" has "$T/log/req_2.json" '"name":"read_file"'
check "planlook: no bash while planning" hasnt "$T/log/req_2.json" '"name":"bash"'
check "planlook: over the budget refused" has "$T/log/req_4.json" 'No more lookups (1 used)'
check "planlook: covers id normalised" has "$T/work/plans/look.json" '"covers":"R1"'
check "planlook: one step given without a list" has "$T/work/plans/look.json" '"done_when":"cc works"'
check "planlook: list sent as text accepted" has "$T/work/plans/look.json" '"done_when":"picked"'
check "planlook: one step per phase asked for" has "$T/log/req_6.json" 'The ONE step of the phase'
check "planlook: steps of a document phase folded into one" has "$T/work/plans/look.json" '"done_when":"seen; seen twice"'
check "planlook: commands kept" has "$T/work/plans/look.json" '"check":"true"'
check "planlook: no further request" [ ! -f "$T/log/req_7.json" ]

# 4e. <profile>.effort is sent as output_config.effort
setup effort
resp_text "$S/resp_1" "Hi."
start_mock "mock.effort = low"
run_tc -p "hello"
stop_mock
check "effort: exit 0" [ "$RC" = 0 ]
check "effort: sent" has "$T/log/req_1.json" '"output_config":{"effort":"low"}'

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

# 15b. bash background = true: a program that keeps running is started, the call returns at once
setup bgrun
resp_tool "$S/resp_1" b1 bash '{"command":"echo up; exec sleep 21","background":true}'
resp_tool "$S/resp_2" b2 bash '{"command":"exit 4","background":true}'
resp_text "$S/resp_3" "started"
start_mock "mode = auto"
run_tc -p "start the server"
stop_mock
check "bgrun: returns with pid and log" has "$T/log/req_2.json" 'running in the background, pid'
check "bgrun: first output shown" has "$T/log/req_2.json" '"content":"up'
check "bgrun: log file written" [ -n "$(ls "$T/work/.tinycode/out/" 2>/dev/null | grep '^bg-')" ]
check "bgrun: program survives tinycode" pkill -f "sleep 21"
check "bgrun: early exit reported" has "$T/log/req_3.json" 'it is NOT running in the background'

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
resp_tool "$S/resp_1" p1 answer "{\"title\":\"Tetris in C\",\"steps\":$STEPS}"
resp_text "$S/resp_2" "Plan saved."
start_mock
run_tc -p "/plan feature naprogramuj tetris"
stop_mock
check "plan: exit 0" [ "$RC" = 0 ]
check "plan: json file" [ -f "$T/work/plans/tetris-in-c.json" ]
check "plan: md file" has "$T/work/plans/tetris-in-c.md" '\[ \] \*\*1. Environment check\*\*'
check "plan: json has steps" has "$T/work/plans/tetris-in-c.json" '"done_when":"a.txt exists","status":"pending"'
check "plan: task stored" has "$T/work/plans/tetris-in-c.json" '"task":"naprogramuj tetris"'
check "plan: the form is offered" has "$T/log/req_1.json" '"name":"answer"'
check "plan: no write tools offered" hasnt "$T/log/req_1.json" '"name":"write_file"'
check "plan: no bash offered" hasnt "$T/log/req_1.json" '"name":"bash"'
check "plan: not executed non-interactively" has "$T/err" 'the plan is not executed now'
check "plan: checklist shown" has "$T/err" 'Tetris in C  \[0/2\]'

# 19. create_plan is validated (missing done_when -> error, model fixes it)
setup planval
freeform
resp_tool "$S/resp_1" p1 answer '{"title":"X","steps":[{"title":"a","done_when":"ok"},{"title":"b"}]}'
resp_tool "$S/resp_2" p2 answer '{"title":"X","steps":[{"title":"a","done_when":"ok"},{"title":"b","done_when":"ok2"}]}'
resp_text "$S/resp_3" "saved"
start_mock
run_tc -p "/plan feature x"
stop_mock
check "planval: error returned" has "$T/log/req_2.json" "has no 'done_when'"
check "planval: fixed plan saved" [ -f "$T/work/plans/x.json" ]

# 19b. lists sent as text ("steps": "[...]") are read as lists; another type is named plainly
setup planstr
freeform
resp_tool "$S/resp_1" p1 answer '{"title":"Y","steps":7}'
resp_tool "$S/resp_2" p2 answer '{"title":"Y","steps":"[{\"title\":\"a\",\"done_when\":\"ok\"},{\"title\":\"b\",\"done_when\":\"ok2\"}]"}'
resp_text "$S/resp_3" "saved"
start_mock
run_tc -p "/plan feature y"
stop_mock
check "planstr: wrong type named" has "$T/log/req_2.json" "'steps' must be a list with at least 2 steps"
check "planstr: list as text accepted" [ -f "$T/work/plans/y.json" ]
check "planstr: both steps saved" has "$T/work/plans/y.json" '"title":"b"'

# 20. approve in the REPL -> tinycode runs the plan step by step; the model works and reports
yes() { resp_text "$S/resp_$1" "YES"; }
setup planok
freeform
resp_tool "$S/resp_1" p1 answer "{\"title\":\"Make files\",\"filename\":\"make-files\",\"steps\":$STEPS}"
resp_tool "$S/resp_2" b1 bash '{"command":"echo checked"}'
resp_text "$S/resp_3" "cc ran fine"
yes 4
resp_tool "$S/resp_5" w1 write_file '{"path":"a.txt","content":"x"}'
resp_text "$S/resp_6" "a.txt written"
yes 7
start_mock "mode = auto"
run_tc_stdin '/plan feature make files\ny\n/todo\n/exit\n'
stop_mock
check "planok: step 1 given" has "$T/log/req_2.json" 'Do step 1 now: Environment check'
check "planok: planning conversation cleared" hasnt "$T/log/req_2.json" '"type":"tool_use"'
check "planok: ask_user offered" has "$T/log/req_2.json" '"name":"ask_user","description"'
check "planok: no plan-changing tools" hasnt "$T/log/req_2.json" '"name":"update_step"'
check "planok: full tools after approval" has "$T/log/req_2.json" '"name":"write_file"'
check "planok: current step in prompt" has "$T/log/req_3.json" 'CURRENT STEP 1: Environment check'
check "planok: closing question" has "$T/log/req_4.json" 'Is step 1 really finished'
check "planok: step 2 becomes current" has "$T/log/req_5.json" 'CURRENT STEP 2: Create files'
check "planok: step 2 starts clean" hasnt "$T/log/req_5.json" '"type":"tool_use"'
check "planok: step 1 report in the journal" has "$T/log/req_5.json" '1. Environment check - cc ran fine'
check "planok: file created" [ -f "$T/work/a.txt" ]
check "planok: json all done" [ "$(grep -o '"status":"done"' "$T/work/plans/make-files.json" | wc -l | tr -d ' ')" = 2 ]
check "planok: report saved" has "$T/work/plans/make-files.md" 'Note: cc ran fine'
check "planok: complete notice" has "$T/out" 'plan complete'
check "planok: no extra requests" [ ! -f "$T/log/req_8.json" ]
check "planok: no thinking field by default" hasnt "$T/log/req_3.json" '"thinking":'
check "planok: /todo shows checklist" has "$T/out" 'done when: a.txt exists'
# stable prefix: the system prompt stays byte-identical while the plan runs (req 2-7);
# the plan state is in the conversation once, as <plan_status>, and stays where it was put
# until the state changes
sysof() { sed -n 's/.*"system":\(.*\),"tools":.*/\1/p' "$T/log/req_$1.json"; }
msgsof() { sed 's/.*"messages"://' "$T/log/req_$1.json"; }
tailof() { sed 's/.*"role":"user"//' "$T/log/req_$1.json"; }
sys_same=1; status_ok=1
for n in 3 4 5 6 7; do
    [ "$(sysof $n)" = "$(sysof 2)" ] || sys_same=0
    [ "$(msgsof $n | grep -o '<plan_status>' | wc -l | tr -d ' ')" = 1 ] || status_ok=0
done
check "planok: system prompt non-empty" [ -n "$(sysof 2)" ]
check "planok: system prompt identical across plan steps" [ "$sys_same" = 1 ]
check "planok: status pointer in system prompt" sh -c 'echo "$1" | grep -q "<plan_status> block"' x "$(sysof 3)"
check "planok: no step state in system prompt" sh -c '! echo "$1" | grep -q -e "CURRENT STEP [0-9]" -e "<plan title="' x "$(sysof 5)"
check "planok: plan_status once in the conversation" [ "$status_ok" = 1 ]
check "planok: status stays in its message inside a step" sh -c '[ "$(echo "$1" | grep -o "<plan_status>.*" | cut -c1-400)" = "$(echo "$2" | grep -o "<plan_status>.*" | cut -c1-400)" ]' x "$(msgsof 3)" "$(msgsof 4)"
check "planok: step 2 status in last message" sh -c 'echo "$1" | grep -q "CURRENT STEP 2: Create files"' x "$(tailof 5)"

# 20a2. compaction inside a plan step asks only for what tinycode does not carry itself
setup plancompact
freeform
resp_tool "$S/resp_1" p1 answer "{\"title\":\"Make files\",\"filename\":\"make-files\",\"steps\":$STEPS}"
resp_tool "$S/resp_2" b1 bash '{"command":"echo checked"}'
sed 's/"input_tokens":100/"input_tokens":30000/' "$S/resp_2" > "$S/resp_2.new" && mv "$S/resp_2.new" "$S/resp_2"
resp_text "$S/resp_3" "SUMMARY-STEP"
resp_text "$S/resp_4" "cc ran fine"
start_mock "mode = auto
mock.context_limit = 32768
mock.think = auto"
run_tc_stdin '/plan feature make files\ny\n/exit\n'
stop_mock
check "plancompact: compacted in the step" has "$T/log/req_3.json" 'Summarize this conversation so the step can go on'
check "plancompact: short notes asked for" has "$T/log/req_3.json" 'At most 250 words'
check "plancompact: output capped" has "$T/log/req_3.json" '"max_tokens":1000'
check "plancompact: summary carried on" has "$T/log/req_4.json" 'SUMMARY-STEP'

# 21. the model reports but says the step is not finished -> it is sent back to work
setup plannudge
mkdir -p "$T/work/plans"
printf '{"title":"P","task":"t","steps":[{"id":1,"title":"First","detail":"","done_when":"f exists","status":"pending","note":""},{"id":2,"title":"Second","detail":"","done_when":"g exists","status":"pending","note":""}]}' > "$T/work/plans/p.json"
resp_text "$S/resp_1" "I will continue later."
resp_text "$S/resp_2" "NO"
resp_tool "$S/resp_3" b1 bash '{"command":"touch f"}'
resp_text "$S/resp_4" "f created"
yes 5
resp_text "$S/resp_6" "g is there"
resp_text "$S/resp_7" "Yes, it holds."
start_mock "mode = auto"
run_tc -p "/plan resume"
stop_mock
check "plannudge: verdict asked" has "$T/log/req_2.json" 'Is step 1 really finished - does \\"f exists\\" hold now'
check "plannudge: sent back to work" has "$T/log/req_3.json" 'Step 1 is not finished: you answered that it is not finished'
check "plannudge: verdict kept as plain text" has "$T/log/req_3.json" '"text":"NO"'
check "plannudge: step 1 done" has "$T/work/plans/p.md" '\[x\] \*\*1. First'
check "plannudge: report is the note" has "$T/work/plans/p.json" '"note":"f created"'
check "plannudge: step 2 done" has "$T/work/plans/p.json" '"note":"g is there"'
check "plannudge: finished" has "$T/err" 'plan complete'
check "plannudge: no extra requests" [ ! -f "$T/log/req_8.json" ]

# 21a. step_done closes a step; a model that keeps repeating a call is asked whether it is finished
setup stepdone
mkdir -p "$T/work/plans"
printf '{"title":"D","steps":[{"id":1,"title":"First","done_when":"f exists","status":"pending"},{"id":2,"title":"Second","done_when":"built","status":"pending"}]}' > "$T/work/plans/d.json"
resp_tool "$S/resp_1" d1 step_done '{"report":"f was created"}'
yes 2
resp_tool "$S/resp_3" b1 bash '{"command":"echo build"}' "The build passed, step 2 is finished."
resp_tool "$S/resp_4" b2 bash '{"command":"echo build"}' "The build passed, step 2 is finished."
resp_tool "$S/resp_5" b3 bash '{"command":"echo build"}'
yes 6
start_mock "mode = auto"
run_tc -p "/plan resume d"
stop_mock
check "stepdone: tool offered" has "$T/log/req_1.json" '"name":"step_done","description"'
check "stepdone: report saved" has "$T/work/plans/d.json" '"note":"f was created"'
check "stepdone: repetition noticed" has "$T/err" 'only repeats calls it already made'
check "stepdone: verdict asked after repetition" has "$T/log/req_6.json" 'Is step 2 really finished'
check "stepdone: last words become the report" has "$T/work/plans/d.json" '"note":"The build passed, step 2 is finished."'
check "stepdone: plan completes" has "$T/err" 'plan complete'
check "stepdone: no extra requests" [ ! -f "$T/log/req_7.json" ]

# 21a2. a cycle of the same reads (A, B, A, B ...) is repetition too
setup stepcycle
mkdir -p "$T/work/plans"
printf 'x\n' > "$T/work/a.txt"; printf 'y\n' > "$T/work/b.txt"
printf '{"title":"Y","steps":[{"id":1,"title":"Look","done_when":"files read","status":"pending"}]}' > "$T/work/plans/y.json"
two_reads() { { sse_head; msg_start; text_block 0 "Check done. Moving to step 2."; tool_block 1 "$2" read_file '{"path":"a.txt"}'; tool_block 2 "$3" read_file '{"path":"b.txt"}'; msg_end tool_use; } > "$1"; }
two_reads "$S/resp_1" r1 r2
two_reads "$S/resp_2" r3 r4
two_reads "$S/resp_3" r5 r6
yes 4
start_mock "mode = auto"
run_tc -p "/plan resume y"
stop_mock
check "stepcycle: noticed after two repeated rounds" has "$T/err" 'only repeats calls it already made'
check "stepcycle: verdict asked" has "$T/log/req_4.json" 'Is step 1 really finished'
check "stepcycle: step closed" has "$T/work/plans/y.json" '"note":"Check done. Moving to step 2."'
check "stepcycle: no fifth request" [ ! -f "$T/log/req_5.json" ]

# 21a3. autonomous run (plan_ask = 0, the default): questions only while the plan is prepared
setup autoplan
freeform
resp_tool "$S/resp_1" p1 answer "{\"title\":\"Make files\",\"filename\":\"make-files\",\"questions\":[\"Which files?\"],\"steps\":$STEPS}"
resp_tool "$S/resp_2" p2 answer "{\"title\":\"Make files\",\"filename\":\"make-files\",\"steps\":$STEPS}"
resp_text "$S/resp_3" "cc ran fine"
yes 4
resp_text "$S/resp_5" "a.txt written"
yes 6
start_mock "mode = auto
plan_ask = 0"
run_tc_stdin '/plan feature make files\nboth of them\n/exit\n'
stop_mock
check "autoplan: planning questions asked" has "$T/log/req_2.json" 'A: both of them'
check "autoplan: approved without asking" has "$T/out" 'plan approved automatically'
check "autoplan: no ask_user tool" hasnt "$T/log/req_3.json" '"name":"ask_user","description"'
check "autoplan: step_done tool" has "$T/log/req_3.json" '"name":"step_done","description"'
check "autoplan: plan completes" has "$T/out" 'plan complete'

setup autoretry
mkdir -p "$T/work/plans"
printf '{"title":"A","steps":[{"id":1,"title":"Hard","done_when":"never","status":"pending"},{"id":2,"title":"Easy","done_when":"ok","status":"pending","user_check":"Does it look right?"}]}' > "$T/work/plans/a.json"
for i in 1 2 3 4 5 6; do resp_tool "$S/resp_$i" b$i bash "{\"command\":\"echo $i\"}"; done
resp_tool "$S/resp_7" a1 ask_user '{"question":"Which colour?"}'
resp_text "$S/resp_8" "easy done"
yes 9
start_mock "mode = auto
plan_ask = 0
step_budget = 2"
run_tc_stdin '/plan resume a\n/exit\n'
stop_mock
check "autoretry: second attempt announced" has "$T/out" 'step 1: attempt 2 of 3 - starting over with a different approach'
check "autoretry: told to change approach" has "$T/log/req_3.json" 'Do NOT repeat it - take a different approach'
check "autoretry: second attempt starts clean" hasnt "$T/log/req_3.json" '"type":"tool_use"'
check "autoretry: journal of the first attempt visible" has "$T/log/req_3.json" 'ran `echo 1` -> exit 0'
check "autoretry: given up after three attempts" has "$T/out" 'step 1 given up after 3 attempts - the plan goes on'
check "autoretry: marked not finished" has "$T/work/plans/a.json" '"status":"skipped","note":"NOT FINISHED - given up after 3 attempts'
check "autoretry: the plan goes on" has "$T/log/req_7.json" 'Do step 2 now: Easy'
check "autoretry: ask_user answered by tinycode" has "$T/log/req_8.json" 'Nobody is asked in this autonomous run'
check "autoretry: user check not asked, recorded" has "$T/work/plans/a.json" 'easy done \[for the user to check: Does it look right?\]'
check "autoretry: plan completes" has "$T/out" 'plan complete'
check "autoretry: open points listed" has "$T/out" '! step 1 (Hard): NOT FINISHED'
check "autoretry: user checks listed" has "$T/out" '? check yourself (step 2): Does it look right?'
check "autoretry: no prompt" hasnt "$T/out" 'ontinue working'

# 21b. a step has a budget of tool calls; when it is used up the user decides
setup autohold
# a step a command decides about is never given up: as long as the result of the command
# moves the model goes on, when it stands still it is told that it goes in circles
mkdir -p "$T/work/plans"
printf '{"title":"H","steps":[{"id":1,"title":"Build","done_when":"ok.txt exists","check":"cat ok.txt","status":"pending"}]}' > "$T/work/plans/h.json"
for i in 1 2 3 4 5 6 7 8; do resp_tool "$S/resp_$i" b$i bash "{\"command\":\"echo $i\"}"; done
resp_tool "$S/resp_9" b9 bash '{"command":"echo fine > ok.txt"}'
resp_tool "$S/resp_10" d1 step_done '{"report":"ok.txt written"}'
start_mock "mode = auto
plan_ask = 0
step_budget = 2"
run_tc_stdin '/plan resume h\n/exit\n'
stop_mock
check "autohold: result moved - the model goes on" has "$T/out" 'step 1: the result of the check changed - the model goes on'
check "autohold: same conversation, told the result" has "$T/log/req_3.json" 'Step 1 is not reported yet. tinycode ran `cat ok.txt` now'
check "autohold: conversation kept" has "$T/log/req_3.json" '"type":"tool_use"'
check "autohold: circles announced" has "$T/out" 'step 1: the model is going in circles - stopped, attempt 2 starts'
check "autohold: told it goes in circles" has "$T/log/req_5.json" 'you were going in circles'
check "autohold: told to try another way" has "$T/log/req_5.json" 'Try another way'
check "autohold: restart is clean" hasnt "$T/log/req_5.json" '"type":"tool_use"'
check "autohold: fourth attempt, not given up" has "$T/out" 'attempt 4 starts'
check "autohold: never given up" hasnt "$T/out" 'given up'
check "autohold: step closed by the command" has "$T/work/plans/h.json" '"status":"done"'
check "autohold: plan completes" has "$T/out" 'plan complete'

setup planbudget
mkdir -p "$T/work/plans"
printf '{"title":"R","steps":[{"id":1,"title":"Only","done_when":"echo works","status":"in_progress"}]}' > "$T/work/plans/r.json"
resp_tool "$S/resp_1" b1 bash '{"command":"echo 1"}'
resp_tool "$S/resp_2" b2 bash '{"command":"echo 2"}'
resp_tool "$S/resp_3" b3 bash '{"command":"echo 3"}'
start_mock "mode = auto
step_budget = 2"
run_tc -p "/plan resume r"
stop_mock
check "planbudget: stopped at the budget" has "$T/err" 'step 1 (Only) used up its 2 tool calls without finishing'
check "planbudget: plan paused" has "$T/err" 'plan paused at step 1'
check "planbudget: no further request" [ ! -f "$T/log/req_3.json" ]
check "planbudget: step still open" has "$T/work/plans/r.json" '"status":"in_progress"'
check "planbudget: no text nudges" hasnt "$T/log/req_2.json" '<reminder>'

setup planbudget2
mkdir -p "$T/work/plans"
printf '{"title":"R","steps":[{"id":1,"title":"Only","done_when":"echo works","status":"pending"},{"id":2,"title":"Other","done_when":"x","status":"pending"}]}' > "$T/work/plans/r.json"
resp_tool "$S/resp_1" b1 bash '{"command":"echo 1"}'
resp_tool "$S/resp_2" b2 bash '{"command":"echo 2"}'
resp_text "$S/resp_3" "echo printed"
yes 4
resp_tool "$S/resp_5" b3 bash '{"command":"echo 3"}'
resp_tool "$S/resp_6" b4 bash '{"command":"echo 4"}'
start_mock "mode = auto
step_budget = 2"
run_tc_stdin '/plan resume r\nc\nd\n/exit\n'
stop_mock
check "planbudget2: continue lets the step finish" has "$T/work/plans/r.json" '"note":"echo printed"'
check "planbudget2: done closes the step" has "$T/work/plans/r.json" '"note":"closed by the user (not checked by tinycode)"'
check "planbudget2: plan completes" has "$T/out" 'plan complete'

# 21c. ask_user: the user answers inline; nobody to ask -> the step is blocked, the plan pauses
setup planblock
mkdir -p "$T/work/plans"
printf '{"title":"B","steps":[{"id":1,"title":"Deploy","done_when":"deployed","status":"pending"},{"id":2,"title":"Check","done_when":"ok","status":"pending"}]}' > "$T/work/plans/b.json"
resp_tool "$S/resp_1" a1 ask_user '{"question":"Which API key?"}'
start_mock "mode = auto"
run_tc -p "/plan resume"
stop_mock
check "planblock: paused with the question" has "$T/err" 'plan paused at step 1: waiting for your answer: Which API key?'
check "planblock: step blocked" has "$T/work/plans/b.json" '"status":"blocked","note":"Which API key?"'
check "planblock: stops" [ ! -f "$T/log/req_2.json" ]

setup planask
mkdir -p "$T/work/plans"
printf '{"title":"B","steps":[{"id":1,"title":"Deploy","done_when":"deployed","status":"blocked","note":"Which API key?"},{"id":2,"title":"Check","done_when":"ok","status":"pending"}]}' > "$T/work/plans/b.json"
resp_tool "$S/resp_1" a1 ask_user '{"question":"Which region?"}'
resp_text "$S/resp_2" "deployed to eu"
yes 3
resp_text "$S/resp_4" "ok"
yes 5
start_mock "mode = auto"
run_tc_stdin '/plan resume b\neu-west\n/exit\n'
stop_mock
check "planask: blocked step resumed" has "$T/log/req_1.json" 'CURRENT STEP 1: Deploy'
check "planask: question shown" has "$T/out" 'Which region?'
check "planask: answer returned" has "$T/log/req_2.json" 'The user answered: eu-west'
check "planask: plan completes" has "$T/out" 'plan complete'

# 21d. rejected with feedback -> revised plan overwrites the same file
setup planfb
freeform
resp_tool "$S/resp_1" p1 answer "{\"title\":\"First\",\"steps\":$STEPS}"
resp_tool "$S/resp_2" p2 answer "{\"title\":\"Revised\",\"steps\":$STEPS}"
resp_text "$S/resp_3" "OK, stopping."
start_mock
run_tc_stdin '/plan feature do x\nn\nmake it shorter\nn\n\n/exit\n'
stop_mock
check "planfb: feedback sent" has "$T/log/req_2.json" 'make it shorter'
check "planfb: given as feedback" has "$T/log/req_2.json" 'the user wants it changed'
check "planfb: revision overwrote same file" has "$T/work/plans/first.json" '"title":"Revised"'
check "planfb: no second file" [ ! -f "$T/work/plans/revised.json" ]
check "planfb: not approved message" has "$T/out" 'not approved - the plan stays'

# 21e. /todo manual edits and /plan template
setup todo
mkdir -p "$T/work/plans"
printf '{"title":"T","steps":[{"id":1,"title":"One","done_when":"x","status":"pending"},{"id":2,"title":"Two","done_when":"y","status":"pending"}]}' > "$T/work/plans/t.json"
resp_text "$S/resp_1" "ok"
start_mock
run_tc_stdin '/plan load t\n/todo done 1 checked by hand\n/todo add Three | z exists\n/todo skip 2\n/todo\n/plan template\n/exit\n'
stop_mock
check "todo: load does not run the plan" [ ! -f "$T/log/req_1.json" ]
check "todo: done saved" has "$T/work/plans/t.json" '"note":"checked by hand"'
check "todo: added step" has "$T/work/plans/t.json" '"title":"Three","detail":"","done_when":"z exists"'
check "todo: skip saved" has "$T/work/plans/t.md" '\[-\] \*\*2. Two'
check "todo: progress shown" has "$T/out" 'T  \[2/3\]'
check "todo: template created" [ -f "$T/home/.tinycode/plan-templates/feature.md" ]
check "todo: template content" has "$T/out" 'Environment check'

# 21f. plan guards: the model cannot change the plan; a new /plan sets the old plan aside
setup planguard
mkdir -p "$T/work/plans"
printf '{"title":"Old","steps":[{"id":1,"title":"One","done_when":"x","status":"done"},{"id":2,"title":"Two","done_when":"y","status":"pending"}]}' > "$T/work/plans/s.json"
resp_tool "$S/resp_1" w1 write_file '{"path":"/somewhere/.tinycode/plans/s.md","content":"# hand edited"}'
resp_tool "$S/resp_2" r1 revise_plan '{"steps":[{"title":"New","done_when":"z"}]}'
resp_tool "$S/resp_3" u1 update_step '{"id":2,"status":"done","note":"x"}'
resp_text "$S/resp_4" "two is done"
yes 5
start_mock "mode = auto"
run_tc -p "/plan resume s"
stop_mock
check "planguard: plan file write refused" has "$T/log/req_2.json" 'generated by tinycode from the plan'
check "planguard: revise_plan refused" has "$T/log/req_3.json" 'the plan is approved and fixed'
check "planguard: update_step refused" has "$T/log/req_4.json" 'tinycode tracks it itself'
check "planguard: no plan-changing tools offered" hasnt "$T/log/req_3.json" '"name":"revise_plan","description"'
check "planguard: no update_step offered" hasnt "$T/log/req_3.json" '"name":"update_step","description"'
check "planguard: no plan_note offered" hasnt "$T/log/req_3.json" '"name":"plan_note","description"'
check "planguard: execution has no create_plan" hasnt "$T/log/req_3.json" '"name":"create_plan","description"'
check "planguard: plan unchanged" hasnt "$T/work/plans/s.json" '"title":"New"'
check "planguard: plan completes" has "$T/err" 'plan complete'

setup planaside
mkdir -p "$T/work/plans"
printf '{"title":"Old","steps":[{"id":1,"title":"One","done_when":"x","status":"done"},{"id":2,"title":"Two","done_when":"y","status":"pending"}]}' > "$T/work/plans/s.json"
resp_tool "$S/resp_1" u1 update_step '{"id":2,"status":"done","note":"x"}'
resp_tool "$S/resp_2" b1 bash '{"command":"echo hi"}'
resp_text "$S/resp_3" "planning"
start_mock
run_tc_stdin '/plan load s\n/plan task spust appku\n/exit\n'
stop_mock
check "planaside: old plan set aside" has "$T/out" 'set aside - /plan resume s continues it'
check "planaside: plan mode has no ask_user" hasnt "$T/log/req_1.json" '"name":"ask_user","description"'
check "planaside: plan mode has the form" has "$T/log/req_1.json" '"name":"answer","description"'
check "planaside: old step tools blocked" has "$T/log/req_2.json" 'not available for this question'
check "planaside: bash not run while planning" has "$T/log/req_3.json" 'not available for this question'
check "planaside: plain text is not an answer" has "$T/err" 'did not answer the question'

# 21g. what only a person can judge: user_check on a step, manual requirements
setup planuser
mkdir -p "$T/work/plans"
printf '{"title":"K","steps":[{"id":1,"title":"Draw","done_when":"drawn","status":"pending","user_check":"Does the chart look right?"},{"id":2,"title":"Two","done_when":"y","status":"pending"}]}' > "$T/work/plans/k.json"
resp_text "$S/resp_1" "drew it"
yes 2
resp_text "$S/resp_3" "drew it bigger"
yes 4
resp_text "$S/resp_5" "two ok"
yes 6
start_mock "mode = auto"
run_tc_stdin '/plan resume k\nn\ntoo small\ny\n/exit\n'
stop_mock
check "planuser: question in the step status" has "$T/log/req_1.json" 'After the step tinycode asks the user: Does the chart look right?'
check "planuser: user asked" has "$T/out" 'Does the chart look right?'
check "planuser: feedback goes to the model" has "$T/log/req_3.json" 'the user checked the result and says it is not right: too small'
check "planuser: confirmation recorded" has "$T/work/plans/k.json" 'drew it bigger \[confirmed by the user: Does the chart look right?\]'
check "planuser: plan completes" has "$T/out" 'plan complete'

setup planmanual
mkdir -p "$T/work/plans"
printf '{"title":"M","phases":[{"key":"verification","title":"Verification","verify":true}],"requirements":[{"id":"R1","text":"adds","acceptance":"2+3 prints 5","status":"pending","evidence":""},{"id":"R2","text":"window opens","acceptance":"a window shows","status":"pending","evidence":"","manual":true}],"steps":[{"id":1,"phase":"verification","title":"Verify requirements","done_when":"all verified","status":"pending"}]}' > "$T/work/plans/m.json"
resp_tool "$S/resp_1" b1 bash '{"command":"echo 5"}'
resp_text "$S/resp_2" "ran it, prints 5"
yes 3
start_mock "mode = auto"
run_tc_stdin '/plan resume m\ny\n/exit\n'
stop_mock
check "planmanual: requirement given on its own" has "$T/log/req_1.json" 'Verify requirement R1 now: adds'
check "planmanual: verdict asked" has "$T/log/req_3.json" 'Is requirement R1 met now'
check "planmanual: R1 verified with the report" has "$T/work/plans/m.json" '"status":"verified","evidence":"ran it, prints 5"'
check "planmanual: user asked for R2" has "$T/out" 'acceptance: a window shows'
check "planmanual: R2 confirmed by the user" has "$T/work/plans/m.json" '"evidence":"confirmed by the user","manual":true'
check "planmanual: no model call for R2" [ ! -f "$T/log/req_4.json" ]
check "planmanual: plan completes" has "$T/out" 'plan complete'

# 21i. checks run by tinycode: a failing check sends the model back; (auto) stages need no model
setup plancheck
mkdir -p "$T/work/plans"
printf '{"title":"C","phases":[{"key":"iterations","title":"Iterations","iterative":true}],"stages":[{"key":"implement","title":"Implement"},{"key":"build","title":"Build","run":true,"auto":true}],"steps":[{"id":1,"phase":"iterations","iter":1,"stage":"implement","title":"Implement: x","done_when":"b.txt exists","status":"pending","check":"test -f b.txt"},{"id":2,"phase":"iterations","iter":1,"stage":"build","title":"Build: x","done_when":"builds","status":"pending","check":"test -f b.txt"},{"id":3,"phase":"iterations","iter":2,"stage":"build","title":"Build: y","done_when":"builds","status":"pending","check":"test -f c.txt"}]}' > "$T/work/plans/c.json"
resp_text "$S/resp_1" "b.txt is there"
resp_tool "$S/resp_2" w1 write_file '{"path":"b.txt","content":"x"}'
resp_text "$S/resp_3" "now it is"
resp_tool "$S/resp_4" w2 write_file '{"path":"c.txt","content":"x"}'
resp_text "$S/resp_5" "fixed the build"
start_mock "mode = auto"
run_tc -p "/plan resume c"
stop_mock
check "plancheck: check announced" has "$T/log/req_1.json" 'tinycode itself runs `test -f b.txt`'
check "plancheck: failed check goes to the model" has "$T/log/req_2.json" 'the check `test -f b.txt` failed'
check "plancheck: no verdict question with a check" hasnt "$T/log/req_2.json" 'really finished'
check "plancheck: check logged" has "$T/work/plans/c.json" 'ran `test -f b.txt` -> exit 0'
check "plancheck: auto stage closed without the model" has "$T/work/plans/c.json" '"note":"tinycode ran `test -f b.txt`: exit 0"'
check "plancheck: failing auto check calls the model" has "$T/log/req_4.json" 'check `test -f c.txt` and it FAILED'
check "plancheck: plan completes" has "$T/err" 'plan complete'
check "plancheck: five requests" [ -f "$T/log/req_5.json" ]
check "plancheck: no sixth request" [ ! -f "$T/log/req_6.json" ]

# 21i2. a check that is prose, not a command (old plan file): dropped, the model's verdict decides
setup planprose
mkdir -p "$T/work/plans"
printf '{"title":"C","steps":[{"id":1,"title":"Env","done_when":"tools work","status":"pending","check":"make je dostupny (make --version funguje)"}]}' > "$T/work/plans/c.json"
resp_text "$S/resp_1" "tools are there"
resp_text "$S/resp_2" "YES"
start_mock "mode = auto"
run_tc -p "/plan resume c"
stop_mock
check "planprose: prose check not announced as a command" hasnt "$T/log/req_1.json" 'tinycode itself runs'
check "planprose: user told" has "$T/err" 'is not a shell command'
check "planprose: verdict asked instead" has "$T/log/req_2.json" 'really finished'
check "planprose: plan completes" has "$T/err" 'plan complete'

# 21i3. the check comes with step_done: prose is refused, a failing command sends the model back
setup donecheck
mkdir -p "$T/work/plans"
printf '{"title":"C","steps":[{"id":1,"title":"Make z","done_when":"z.txt exists","status":"pending"}]}' > "$T/work/plans/c.json"
resp_tool "$S/resp_1" d1 step_done '{"report":"done","check":"z.txt je vytvoren (existuje)"}'
resp_tool "$S/resp_2" d2 step_done '{"report":"done","check":"test -f z.txt"}'
resp_tool "$S/resp_3" w1 write_file '{"path":"z.txt","content":"x"}'
resp_tool "$S/resp_4" d3 step_done '{"report":"z.txt written","check":"test -f z.txt"}'
start_mock "mode = auto"
run_tc -p "/plan resume c"
stop_mock
check "donecheck: prose check refused" has "$T/log/req_2.json" 'is not a shell command'
check "donecheck: failing check goes to the model" has "$T/log/req_3.json" 'your check `test -f z.txt` failed'
check "donecheck: no verdict question after a passing check" [ ! -f "$T/log/req_5.json" ]
check "donecheck: plan completes" has "$T/err" 'plan complete'

# 21g2. Anthropic web search (server tool): sent instead of our web_search; its blocks go back
# unchanged and a paused turn is resumed without a new user message
setup srvsearch
{ sse_head; msg_start
  ev content_block_start '{"type":"content_block_start","index":0,"content_block":{"type":"server_tool_use","id":"srvtoolu_1","name":"web_search","input":{}}}'
  ev content_block_delta '{"type":"content_block_delta","index":0,"delta":{"type":"input_json_delta","partial_json":"{\"query\":\"tinycode release\"}"}}'
  ev content_block_stop '{"type":"content_block_stop","index":0}'
  ev content_block_start '{"type":"content_block_start","index":1,"content_block":{"type":"web_search_tool_result","tool_use_id":"srvtoolu_1","content":[{"type":"web_search_result","url":"https://example.org/rel","title":"Release notes","encrypted_content":"ENCRYPTED1"}]}}'
  ev content_block_stop '{"type":"content_block_stop","index":1}'
  msg_end pause_turn; } > "$S/resp_1"
resp_text "$S/resp_2" "The latest release is 9.9."
start_mock "mock.web_search = anthropic"
run_tc -p "what is the latest release?"
stop_mock
check "srvsearch: server tool sent" has "$T/log/req_1.json" '"type":"web_search_20260209","name":"web_search"'
check "srvsearch: own web_search left out" hasnt "$T/log/req_1.json" 'DuckDuckGo'
check "srvsearch: query shown" has "$T/err" 'web_search(tinycode release)'
check "srvsearch: results shown" has "$T/err" 'Release notes - https://example.org/rel'
check "srvsearch: result block sent back" has "$T/log/req_2.json" '"encrypted_content":"ENCRYPTED1"'
check "srvsearch: resumed without a user message" hasnt "$T/log/req_2.json" 'stopped after thinking'
check "srvsearch: answer shown" has "$T/out" 'latest release is 9.9'
check "srvsearch: two requests" [ ! -f "$T/log/req_3.json" ]

# 21g3. remember: a note goes to TINYCODE.md and is part of the system prompt from then on
setup remember
resp_tool "$S/resp_1" r1 remember '{"note":"xyz(a, b) must be called after init_xyz()"}'
resp_text "$S/resp_2" "noted"
start_mock "mode = auto"
run_tc -p "zapamatuj si jak se pracuje s funkci xyz"
stop_mock
check "remember: tool offered" has "$T/log/req_1.json" '"name":"remember"'
check "remember: note written" has "$T/work/TINYCODE.md" '^- xyz(a, b) must be called after init_xyz()'
check "remember: notes section" has "$T/work/TINYCODE.md" '^## Notes'
check "remember: in the next request already" has "$T/log/req_2.json" 'project_instructions path=.*xyz(a, b) must be called'
resp_text "$S/resp_1" "hello"
rm -f "$T/log/"*
start_mock
run_tc -p "ahoj"
stop_mock
check "remember: loaded in a new session" has "$T/log/req_1.json" 'xyz(a, b) must be called after init_xyz()'

# 21g4. web_fetch of a Stack Exchange question goes through the public API (the site itself
# answers non-browsers with a Cloudflare challenge, HTTP 403)
setup sefetch
printf '200\nContent-Type: application/json\n\n{"items":[{"tags":["macos","screen-capture"],"score":40,"answer_count":2,"title":"How do I find the windowid &amp; pass it?","body":"<p>I want <code>screencapture -l</code>.</p>"}]}' > "$S/resp_1"
printf '200\nContent-Type: application/json\n\n{"items":[{"is_accepted":true,"score":31,"body":"<p>Use <code>GetWindowID</code>.</p>"},{"is_accepted":false,"score":4,"body":"<p>Or osascript.</p>"}]}' > "$S/resp_2"
printf '403\nContent-Type: text/html\n\n<html><title>Just a moment...</title><script src="https://challenges.cloudflare.com/x"></script></html>' > "$S/resp_3"
start_mock
B="http://127.0.0.1:$PORT"
(cd "$T/work" && TINYCODE_STACKEXCHANGE_API=$B "$TC" --run-tool web_fetch '{"url":"https://apple.stackexchange.com/questions/56561/how-do-i-find-the-windowid"}' > "$T/o1" 2>&1)
(cd "$T/work" && "$TC" --run-tool web_fetch "{\"url\":\"$B/blocked\"}" > "$T/o2" 2>&1)
stop_mock
check "sefetch: question asked from the API" has "$T/log/req_1.head" '/2.3/questions/56561?site=apple.stackexchange.com&filter=withbody'
check "sefetch: answers asked from the API" has "$T/log/req_2.head" '/2.3/questions/56561/answers?site=apple.stackexchange.com'
check "sefetch: title" has "$T/o1" 'How do I find the windowid & pass it?'
check "sefetch: tags and score" has "$T/o1" 'Score: 40 | Answers: 2 | Tags: macos screen-capture'
check "sefetch: question text" has "$T/o1" 'I want screencapture -l'
check "sefetch: accepted answer" has "$T/o1" 'Answer 1 (score 31, accepted)'
check "sefetch: second answer" has "$T/o1" 'Or osascript'
check "sefetch: challenge explained" has "$T/o2" 'Cloudflare challenge'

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
freeform
resp_tool "$S/resp_1" p1 answer "{\"title\":\"Do x\",\"steps\":$STEPS}"
resp_text "$S/resp_2" "checked"
yes 3
resp_text "$S/resp_4" "created"
yes 5
start_mock
run_tc_stdin '/plan feature do x\nn\n\nano\n/exit\n'
stop_mock
check "planyes: left unapproved first" has "$T/out" 'not approved - the plan stays'
check "planyes: a plain yes runs the saved plan" has "$T/out" 'plan approved - executing'
check "planyes: step 1 given" has "$T/log/req_2.json" 'Do step 1 now: Environment check'
check "planyes: plan completes" has "$T/out" 'plan complete'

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
resp_tool "$S/resp_1" p1 answer "{\"title\":\"Dice STL Generator\",\"steps\":$STEPS}"
resp_text "$S/resp_2" "saved"
start_mock
run_tc -p "/plan feature dice"
stop_mock
check "planhead: named from title" [ -f "$T/work/plans/dice-stl-generator.json" ]

# 30a. classic phase template: phases are enforced and shown
setup phases
mkdir -p "$T/home/.tinycode"
printf '## Phases\n- environment: Environment check - tools\n- analysis: Analysis of the current state - inspect\n- design: Solution design - decide\n- implementation: Implementation - code\n- build: Build - build\n- tests: Tests - test\n- docs?: Documentation - readme\n' > "$T/home/.tinycode/plan-template.md"
resp_tool "$S/resp_1" p1 answer '{"title":"Tetris","environment":[{"title":"Check cc","done_when":"cc works"}],"implementation":[{"title":"Code","done_when":"builds"}]}'
resp_tool "$S/resp_2" p2 answer '{"title":"Tetris","environment":[{"title":"Check cc","done_when":"cc works"}],"analysis":[{"title":"Look at dir","done_when":"listed"}],"design":[{"done_when":"decided"}],"implementation":[{"title":"Code","done_when":"compiles"}],"build":[{"title":"make","done_when":"make ok"}],"tests":[{"title":"Tests","done_when":"tests pass"}],"docs":[{"title":"README","done_when":"README exists"}]}'
resp_text "$S/resp_3" "saved"
start_mock
run_tc -p "/plan feature tetris"
stop_mock
check "phases: template phases in prompt" has "$T/log/req_1.json" 'analysis: Analysis of the current state'
check "phases: missing phase rejected" has "$T/log/req_2.json" "'analysis' (Analysis of the current state) is missing"
check "phases: step named after its phase" has "$T/work/plans/tetris.json" '"title":"Solution design"'
check "phases: plan saved" [ -f "$T/work/plans/tetris.json" ]
check "phases: md grouped by phase" has "$T/work/plans/tetris.md" '## Solution design'
check "phases: json keeps phase" has "$T/work/plans/tetris.json" '"phase":"build"'
check "phases: checklist grouped" has "$T/err" 'Analysis of the current state'

# 30b. SDLC default template: questions, requirements, docs, iterations, gates, verification
setup sdlc
resp_tool "$S/resp_1" q1 answer '{"title":"Calc","questions":["Support decimals?"],"requirements":[{"text":"adds","acceptance":"prints 5"}]}'
resp_tool "$S/resp_2" p1 answer '{"title":"Calc","requirements":[{"text":"adds two numbers","acceptance":"./calc 2 + 3 prints 5"}]}'
resp_tool "$S/resp_3" p3 answer '{"iterations":[{"title":"Addition","covers":["R1"],"detail":"calc.c","test":"./calc 2 + 3"}]}'
resp_tool "$S/resp_4" p4 answer '{"environment":[{"title":"Check cc","done_when":"cc works"}],"analysis":[{"title":"Look around","done_when":"dir listed"}],"design":[{"title":"Pick files","done_when":"calc.c decided"}]}'
resp_text "$S/resp_5" "cc 15"
yes 6
resp_tool "$S/resp_7" p2 answer '{"build":"true","test":"test -f calc.c"}'
resp_tool "$S/resp_8" f8 answer '{"findings":"nothing to look up, the folder is empty"}'
resp_tool "$S/resp_9" a1 answer '{"text":"Empty directory, nothing to reuse."}'
resp_tool "$S/resp_10" a2 answer '{"text":"None yet, the folder is empty."}'
resp_tool "$S/resp_11" a3 answer '{"text":"Only cc is available here."}'
resp_tool "$S/resp_12" f12 answer '{"findings":"nothing to look up, the folder is empty"}'
resp_tool "$S/resp_13" d1 answer '{"text":"One program, nothing else."}'
resp_tool "$S/resp_14" d2 answer '{"text":"calc.c and a Makefile"}'
resp_tool "$S/resp_15" d3 answer '{"text":"main(argc, argv) only"}'
resp_tool "$S/resp_16" d4 answer '{"text":"R1: calc.c main function"}'
resp_tool "$S/resp_17" d5 answer '{"text":"Start: sh selftest.sh. Scenario: run the program with 2 + 3. Report: one line on stdout."}'
resp_tool "$S/resp_18" w1 write_file '{"path":"calc.c","content":"int main(){return 0;}\n"}'
resp_text "$S/resp_19" "written"
yes 20
resp_text "$S/resp_21" "tests ok"
resp_tool "$S/resp_22" s1 write_file '{"path":"selftest.sh","content":"if test -f calc.c; then echo \"R1 PASS\"; else echo \"R1 FAIL: calc.c is missing\"; fi\n"}'
resp_tool "$S/resp_23" s2 step_done '{"report":"tests ok, selftest.sh starts the program","check":"sh selftest.sh"}'
resp_text "$S/resp_24" "reviewed"
yes 25
resp_tool "$S/resp_26" r1 read_file '{"path":"calc.c"}'
resp_tool "$S/resp_27" r2 read_file '{"path":"selftest.sh"}'
resp_text "$S/resp_28" "no issues"
yes 29
start_mock "mode = auto"
run_tc_stdin '/plan feature kalkulacka\nno decimals\ny\n/exit\n'
stop_mock
check "sdlc: question asked" has "$T/out" 'Q1: Support decimals?'
check "sdlc: answer sent" has "$T/log/req_2.json" 'A: no decimals'
check "sdlc: stages named with the iterations" has "$T/log/req_3.json" 'Implement -> Build -> Test -> Code review'
check "sdlc: commands agreed after the environment check" has "$T/log/req_7.json" 'fix the commands this project is built'
check "sdlc: commands not asked while planning" hasnt "$T/log/req_3.json" 'With which commands'
check "sdlc: implementing is checked by the build" has "$T/work/plans/calc.md" 'Implement: Addition'
check "sdlc: commands kept in the plan" has "$T/work/plans/calc.json" '"commands":{"build":"true","test":"test -f calc.c"}'
check "sdlc: run tool offered afterwards" has "$T/log/req_18.json" '"name":"run","description"'
check "sdlc: implementing has no bash" hasnt "$T/log/req_18.json" '"name":"bash","description"'
check "sdlc: commands shown to the step" has "$T/log/req_18.json" 'start them with the tool run'
check "sdlc: the user is asked once" hasnt "$T/log/req_2.json" '"questions":{'
check "sdlc: requirements shown" has "$T/out" 'R1'
check "sdlc: step 1 given" has "$T/log/req_5.json" 'Do step 1 now: Check cc'
check "sdlc: one lookup round per document" has "$T/log/req_8.json" 'look up what it needs'
check "sdlc: empty project offers no file tools" hasnt "$T/log/req_8.json" '"name":"read_file"'
check "sdlc: sections written without tools" hasnt "$T/log/req_9.json" '"name":"web_search"'
check "sdlc: lookups of a document follow the step budget" has "$T/log/req_8.json" 'at most 24 lookups'
check "sdlc: findings carried to the sections" has "$T/log/req_9.json" 'nothing to look up, the folder is empty'
check "sdlc: document asked by sections" has "$T/log/req_9.json" 'Write the section \\"Current state\\"'
check "sdlc: earlier sections carried on" has "$T/log/req_10.json" 'Empty directory, nothing to reuse'
check "sdlc: each section in a fresh context" hasnt "$T/log/req_10.json" '"tool_use"'
check "sdlc: design sees the analysis" has "$T/log/req_13.json" 'calc.analysis.md'
check "sdlc: design document put together" has "$T/work/plans/calc.design.md" '## Requirements coverage'
check "sdlc: analysis document put together" has "$T/work/plans/calc.analysis.md" '## Constraints and risks'
check "sdlc: no checkpoint" hasnt "$T/log/req_15.json" 'CHECKPOINT'
check "sdlc: no self-test step before the product" hasnt "$T/work/plans/calc.md" 'Write the self-test'
check "sdlc: implementing comes right after the design" has "$T/log/req_18.json" 'CURRENT STEP 4: Implement: Addition'
check "sdlc: self-test explained in the test step" has "$T/log/req_21.json" 'Self-test: the product exists now'
check "sdlc: self-test demanded in the test step" has "$T/log/req_22.json" 'the product has no self-test yet'
check "sdlc: self-test run when reported" has "$T/out" 'check(sh selftest.sh)'
check "sdlc: self-test command kept" has "$T/work/plans/calc.json" '"selftest":"sh selftest.sh"'
check "sdlc: self-test shown to later steps" has "$T/log/req_24.json" 'Self-test of the product: `sh selftest.sh`'
check "sdlc: docs listed in journal" has "$T/log/req_18.json" 'Document (Analysis of the current state): plans/calc.analysis.md'
check "sdlc: build run by tinycode, no model call" has "$T/work/plans/calc.json" '"note":"tinycode ran `true`: exit 0"'
check "sdlc: test command announced" has "$T/log/req_21.json" 'tinycode runs `test -f calc.c` as well'
check "sdlc: test command run" has "$T/work/plans/calc.json" 'ran `test -f calc.c` -> exit 0'
check "sdlc: self-test announced in the test step" has "$T/log/req_21.json" 'it must print PASS for R1'
check "sdlc: review refers to design" has "$T/log/req_24.json" 'Check the code against the design in plans/calc.design.md'
check "sdlc: review needs reading" has "$T/log/req_26.json" 'read_file these files'
check "sdlc: requirement verified by the self-test" has "$T/out" 'requirement R1 verified by the self-test'
check "sdlc: requirement verified" has "$T/work/plans/calc.json" '"status":"verified","evidence":"self-test `sh selftest.sh` reports R1 PASS"'
check "sdlc: md iteration header" has "$T/work/plans/calc.md" '### Iteration 1: Addition (R1)'
check "sdlc: md requirements" has "$T/work/plans/calc.md" '## Requirements (1/1 verified)'
check "sdlc: md links docs" has "$T/work/plans/calc.md" '\[calc.design.md\](calc.design.md)'
check "sdlc: md shows the check" has "$T/work/plans/calc.md" 'Check (run by tinycode): `true`'
check "sdlc: complete" has "$T/out" 'plan complete'
check "sdlc: md shows the self-test" has "$T/work/plans/calc.md" 'Self-test (run by tinycode): `sh selftest.sh`'
check "sdlc: review reads the self-test too" has "$T/log/req_26.json" 'selftest.sh'
check "sdlc: no model call for the verification" [ ! -f "$T/log/req_30.json" ]

# 30c. self-test in the test stage of the iterations: written with the product; a PASS for
# a requirement of an iteration that has not run yet is refused
setup selftest2
mkdir -p "$T/work/plans"
printf '{"title":"G2","phases":[{"key":"iterations","title":"Iterations","iterative":true},{"key":"verification","title":"Verification","verify":true}],"stages":[{"key":"implement","title":"Implement"},{"key":"test","title":"Test","selftest":true}],"requirements":[{"id":"R1","text":"a","acceptance":"a.txt is there","status":"pending"},{"id":"R2","text":"b","acceptance":"b.txt is there","status":"pending"}],"steps":[{"id":1,"phase":"iterations","iter":1,"stage":"implement","covers":"R1","title":"Implement: a","done_when":"written","status":"pending"},{"id":2,"phase":"iterations","iter":1,"stage":"test","covers":"R1","title":"Test: a","done_when":"tests pass","status":"pending"},{"id":3,"phase":"iterations","iter":2,"stage":"implement","covers":"R2","title":"Implement: b","done_when":"written","status":"pending"},{"id":4,"phase":"iterations","iter":2,"stage":"test","covers":"R2","title":"Test: b","done_when":"tests pass","status":"pending"},{"id":5,"phase":"verification","title":"Verify requirements against acceptance criteria","done_when":"every requirement is verified","status":"pending"}]}' > "$T/work/plans/g2.json"
resp_tool "$S/resp_1" a1 write_file '{"path":"a.txt","content":"a\n"}'
resp_text "$S/resp_2" "a written"
yes 3
resp_tool "$S/resp_4" b1 step_done '{"report":"tested"}'
resp_tool "$S/resp_5" b2 step_done '{"report":"tested","check":"echo R1 PASS; echo R2 PASS"}'
resp_tool "$S/resp_6" b3 write_file '{"path":"selftest.sh","content":"for r in a:R1 b:R2; do if test -f ${r%%:*}.txt; then echo \"${r#*:} PASS\"; else echo \"${r#*:} FAIL: not written yet\"; fi; done\n"}'
resp_tool "$S/resp_7" b4 step_done '{"report":"selftest.sh checks the files","check":"sh selftest.sh"}'
resp_tool "$S/resp_8" c1 write_file '{"path":"b.txt","content":"b\n"}'
resp_text "$S/resp_9" "b written"
yes 10
resp_tool "$S/resp_11" d1 step_done '{"report":"self-test extended"}'
start_mock "mode = auto
plan_ask = 0"
run_tc -p "/plan resume g2"
stop_mock
check "selftest2: not mentioned while implementing" hasnt "$T/log/req_1.json" 'Self-test:'
check "selftest2: explained in the test step" has "$T/log/req_4.json" 'Self-test: the product exists now'
check "selftest2: later requirements named" has "$T/log/req_4.json" 'R2 belong to later iterations: they must not print PASS yet'
check "selftest2: command demanded" has "$T/log/req_5.json" 'the product has no self-test yet'
check "selftest2: early PASS refused" has "$T/log/req_6.json" 'reports PASS for R2, but the iterations that write them have not run yet'
check "selftest2: refused command not kept" hasnt "$T/work/plans/g2.json" '"selftest":"echo'
check "selftest2: honest self-test kept" has "$T/work/plans/g2.json" '"selftest":"sh selftest.sh"'
check "selftest2: second iteration extends it" has "$T/log/req_11.json" 'the product checks itself with `sh selftest.sh`. In this step add its checks for R2'
check "selftest2: run without a new command" has "$T/work/plans/g2.json" '"evidence":"self-test `sh selftest.sh` reports R2 PASS"'
check "selftest2: R1 verified too" has "$T/work/plans/g2.json" '"evidence":"self-test `sh selftest.sh` reports R1 PASS"'
check "selftest2: plan completes" has "$T/err" 'plan complete'
check "selftest2: no request for the verification" [ ! -f "$T/log/req_12.json" ]

# 30d. plans of 0.8.0 with the step that writes the self-test first: the command comes with
# the report, must not pass yet, then decides
setup selftest
mkdir -p "$T/work/plans"
printf '{"title":"G","phases":[{"key":"selftest","title":"Self-test first","selftest":true},{"key":"iterations","title":"Iterations","iterative":true},{"key":"verification","title":"Verification","verify":true}],"stages":[{"key":"implement","title":"Implement"},{"key":"test","title":"Test","run":true}],"requirements":[{"id":"R1","text":"moves","acceptance":"left key moves the piece","status":"pending"},{"id":"R2","text":"clears","acceptance":"a full row disappears","status":"pending"},{"id":"R3","text":"looks good","acceptance":"nice colours","status":"pending","manual":true}],"steps":[{"id":1,"phase":"selftest","title":"Write the self-test","done_when":"it fails","status":"pending"},{"id":2,"phase":"iterations","iter":1,"stage":"implement","covers":"R1,R2,R3","title":"Implement: game","done_when":"written","status":"pending"},{"id":3,"phase":"iterations","iter":1,"stage":"test","covers":"R1,R2,R3","title":"Test: game","done_when":"tests pass","status":"pending"},{"id":4,"phase":"verification","title":"Verify requirements against acceptance criteria","done_when":"every requirement is verified","status":"pending"}]}' > "$T/work/plans/g.json"
resp_tool "$S/resp_1" a1 step_done '{"report":"self-test written"}'
resp_tool "$S/resp_2" a2 step_done '{"report":"self-test written","check":"echo R1 PASS; echo R2 PASS"}'
resp_tool "$S/resp_3" a3 write_file '{"path":"selftest.sh","content":"for r in R1 R2; do if grep -q $r game.txt 2>/dev/null; then echo \"$r PASS\"; else echo \"$r FAIL: not in the game\"; fi; done\nprintf \"\\211PNG\\r\\n\\032\\n\" > selftest.png\n"}'
resp_tool "$S/resp_4" a4 step_done '{"report":"selftest.sh starts the game","check":"sh selftest.sh"}'
resp_tool "$S/resp_5" b1 write_file '{"path":"game.txt","content":"R1\n"}'
resp_text "$S/resp_6" "game written"
yes 7
resp_tool "$S/resp_8" c1 bash '{"command":"true"}'
resp_text "$S/resp_9" "tests pass"
resp_tool "$S/resp_10" c2 write_file '{"path":"game.txt","content":"R1\nR2\n"}'
resp_text "$S/resp_11" "row clearing fixed"
resp_tool "$S/resp_12" c3 read_file '{"path":"selftest.png"}'
resp_text "$S/resp_13" "the picture shows the board with both rows"
start_mock "mode = auto
plan_ask = 0"
run_tc -p "/plan resume g"
stop_mock
check "selftest: step explained" has "$T/log/req_1.json" 'Self-test step. Do these three things'
check "selftest: only reported requirements expected" has "$T/log/req_1.json" 'Lines expected: R1, R2.'
check "selftest: command demanded" has "$T/log/req_2.json" 'give the command that starts the product in self-test mode'
check "selftest: passing before the feature refused" has "$T/log/req_3.json" 'already reports PASS for every requirement'
check "selftest: failing self-test accepted" has "$T/work/plans/g.json" '"selftest":"sh selftest.sh"'
check "selftest: no verdict question" hasnt "$T/log/req_5.json" 'really finished'
check "selftest: run after the test step" has "$T/log/req_10.json" 'does not report PASS for: R2 (FAIL)'
check "selftest: output goes to the model" has "$T/log/req_10.json" 'R2 FAIL: not in the game'
check "selftest: R1 verified without the model" has "$T/work/plans/g.json" '"evidence":"self-test `sh selftest.sh` reports R1 PASS"'
check "selftest: R2 verified without the model" has "$T/work/plans/g.json" '"evidence":"self-test `sh selftest.sh` reports R2 PASS"'
check "selftest: manual requirement left to the user" has "$T/work/plans/g.json" '"status":"deferred"'
check "selftest: plan completes" has "$T/err" 'plan complete'
check "selftest: screenshot explained" has "$T/log/req_1.json" 'saves a picture of the final screen as selftest.png'
check "selftest: model must look at the screenshot" has "$T/log/req_12.json" 'Look at it now (read_file selftest.png)'
check "selftest: screenshot sent as an image" has "$T/log/req_13.json" '"type":"image"'
check "selftest: look recorded" has "$T/work/plans/g.json" 'read selftest.png'
check "selftest: no request for the verification" [ ! -f "$T/log/req_14.json" ]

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

# 35. a plan saved by an older version: (review) phases hold nothing, old plan tools are refused
setup checkpoint
mkdir -p "$T/work/plans"
printf '{"title":"C","phases":[{"key":"analysis","title":"Analysis","review":true},{"key":"implementation","title":"Impl"},{"key":"tests","title":"Tests"}],"review":{"phase":"analysis","snapshot":[]},"steps":[{"id":1,"phase":"analysis","title":"Analyse","done_when":"read","status":"pending"},{"id":2,"phase":"implementation","title":"Code","done_when":"builds","status":"pending"},{"id":3,"phase":"tests","title":"Test","done_when":"pass","status":"pending"}]}' > "$T/work/plans/c.json"
resp_text "$S/resp_1" "parser lives in p.c"
yes 2
resp_tool "$S/resp_3" a1 add_step '{"after":2,"title":"Refactor p.c","done_when":"p.c split"}'
resp_text "$S/resp_4" "coded"
yes 5
resp_text "$S/resp_6" "pass"
yes 7
start_mock "mode = auto"
run_tc -p "/plan resume c"
stop_mock
check "checkpoint: none after analysis" hasnt "$T/log/req_3.json" 'CHECKPOINT'
check "checkpoint: findings in the journal" has "$T/log/req_3.json" '1. Analyse - parser lives in p.c'
check "checkpoint: add_step refused" has "$T/log/req_4.json" 'the plan is approved and fixed'
check "checkpoint: plan unchanged" hasnt "$T/work/plans/c.json" 'Refactor p.c'
check "checkpoint: plan completes" has "$T/err" 'plan complete'

# 36. plan journal: actions logged automatically, reports kept; step_context = keep keeps the conversation
setup journal
mkdir -p "$T/work/plans"
printf '{"title":"J","steps":[{"id":1,"title":"Make file","done_when":"a.txt","status":"in_progress"},{"id":2,"title":"Check","done_when":"ok","status":"pending"}]}' > "$T/work/plans/j.json"
resp_tool "$S/resp_1" w1 write_file '{"path":"a.txt","content":"x"}'
resp_tool "$S/resp_2" b1 bash '{"command":"cat a.txt"}'
resp_text "$S/resp_3" "a.txt holds the config"
yes 4
resp_text "$S/resp_5" "ok"
yes 6
start_mock "mode = auto
step_context = keep"
run_tc -p "/plan resume j"
stop_mock
check "journal: write logged" has "$T/work/plans/j.json" '"log":"wrote a.txt\\nran `cat a.txt` -> exit 0"'
check "journal: not repeated inside its own step" hasnt "$T/log/req_3.json" 'did: wrote a.txt'
check "journal: in the prompt of the next step" has "$T/log/req_5.json" 'did: wrote a.txt; ran `cat a.txt` -> exit 0'
check "journal: report saved" has "$T/work/plans/j.json" '"note":"a.txt holds the config"'
check "journal: report visible to the next step" has "$T/log/req_5.json" '1. Make file - a.txt holds the config'
check "journal: md has log" has "$T/work/plans/j.md" '    - wrote a.txt'
check "journal: keep mode keeps the conversation" has "$T/log/req_5.json" '"type":"tool_use"'
check "journal: next step announced" has "$T/log/req_5.json" 'Do step 2 now: Check'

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
resp_tool "$S/resp_1" t0 answer '{"type":"nonsense"}'
resp_tool "$S/resp_2" t1 answer '{"type":"research"}'
resp_tool "$S/resp_3" p1 answer '{"title":"TLS libs","requirements":[{"text":"Which TLS lib fits PPC?","acceptance":"a named library with reasons"}]}'
resp_tool "$S/resp_4" p2 answer '{"scope":[{"done_when":"written"}],"sources":[{"title":"Find","done_when":"3 sources"}],"analysis":[{"title":"Compare","done_when":"compared"}],"report":[{"title":"Report","done_when":"REPORT.md"}]}'
start_mock
run_tc -p "/plan zjisti jakou TLS knihovnu pouzit na PowerPC"
stop_mock
check "ptype: catalogue offered" has "$T/log/req_1.json" '- bugfix: fix a bug'
check "ptype: the form is offered" has "$T/log/req_1.json" '"enum":\["feature","bugfix","research"'
check "ptype: unknown type refused" has "$T/log/req_2.json" 'Unknown kind of work'
check "ptype: kind of work carried on" has "$T/log/req_3.json" 'research: find out'
check "ptype: questions numbered Q" has "$T/work/plans/tls-libs.json" '"id":"Q1"'
check "ptype: plan saved with type" has "$T/work/plans/tls-libs.json" '"type":"research"'
check "ptype: md shows type" has "$T/work/plans/tls-libs.md" 'Type: research'
check "ptype: report doc linked" has "$T/work/plans/tls-libs.md" 'REPORT.md'

# 40. /plan bug: reproduce (must fail) -> root cause -> fix -> same repro passes -> regression -> review
setup bugfix
resp_tool "$S/resp_1" p0 answer '{"title":"Missing","symptom":"fixed.txt is missing","expected":"the file exists","trigger":"ls"}'
resp_tool "$S/resp_2" p1 answer '{"environment":[{"title":"env","done_when":"ok"},{"title":"env two","detail":"read the sources","done_when":"read"}],"reproduce":[{"title":"Reproduce","done_when":"fails"}],"rootcause":[{"title":"Root cause","done_when":"found"}],"fix":[{"title":"Fix","done_when":"fixed"},{"title":"Fix more","done_when":"fixed too"}],"verify":[{"title":"Verify","done_when":"passes"}],"regression":[{"title":"Regression test","done_when":"test"}],"review":[{"title":"Review","done_when":"read"}]}'
resp_text "$S/resp_3" "sh ok"
yes 4
resp_tool "$S/resp_5" c1 answer '{"build":"","test":""}'
resp_tool "$S/resp_6" d1 write_file '{"path":"plans/missing.bug.md","content":"# Bug\n## Symptom\nfixed.txt is missing\n## Expected behaviour\nfile exists\n## Reproduction\ntest -f fixed.txt\n"}'
resp_text "$S/resp_7" "described"
yes 8
resp_tool "$S/resp_9" b1 bash '{"command":"test -f fixed.txt"}'
resp_text "$S/resp_10" "reproduced: exit 1"
yes 11
resp_tool "$S/resp_12" f12 answer '{"findings":"nothing to look up, the folder is empty"}'
resp_tool "$S/resp_13" c1 answer '{"text":"nobody creates the file fixed.txt"}'
resp_tool "$S/resp_14" c2 answer '{"text":"only here, nowhere else in the project"}'
resp_tool "$S/resp_15" c3 answer '{"text":"create the file fixed.txt"}'
resp_tool "$S/resp_16" w1 write_file '{"path":"fixed.txt","content":"ok"}'
resp_text "$S/resp_17" "created"
yes 18
resp_tool "$S/resp_19" b2 bash '{"command":"true"}'
resp_text "$S/resp_20" "tests pass"
yes 21
resp_tool "$S/resp_22" b3 bash '{"command":"test -f fixed.txt"}'
resp_text "$S/resp_23" "repro passes"
yes 24
resp_tool "$S/resp_25" b4 bash '{"command":"true"}'
resp_text "$S/resp_26" "regression test runs"
yes 27
resp_text "$S/resp_28" "reviewed"
yes 29
resp_tool "$S/resp_30" r1 read_file '{"path":"fixed.txt"}'
resp_text "$S/resp_31" "fix is right"
yes 32
start_mock "mode = auto"
run_tc_stdin '/plan bug fixed.txt chybi\ny\n/exit\n'
stop_mock
check "bugfix: several environment steps folded into one" [ "$(grep -o '"phase":"environment"' "$T/work/plans/missing.json" | wc -l | tr -d ' ')" = 1 ]
check "bugfix: several fix steps folded into one" [ "$(grep -o '"phase":"fix"' "$T/work/plans/missing.json" | wc -l | tr -d ' ')" = 1 ]
check "bugfix: folded step keeps the details" has "$T/work/plans/missing.json" 'env two: read the sources'
check "bugfix: type from command" has "$T/out" 'plan type: bugfix'
check "bugfix: bug form used" has "$T/log/req_1.json" '"symptom":{'
check "bugfix: told not to guess the cause" has "$T/log/req_1.json" 'do NOT guess why it happens'
check "bugfix: phases described in the steps form" has "$T/log/req_2.json" 'reproduce: Reproduce - write the smallest command'
check "bugfix: symptom travels with the task" has "$T/work/plans/missing.json" 'Symptom: fixed.txt is missing'
check "bugfix: type not asked when given" hasnt "$T/log/req_1.json" 'What kind of work'
check "bugfix: repro must fail hint" has "$T/log/req_6.json" 'reproduction that FAILS'
check "bugfix: repro demanded before closing" has "$T/log/req_9.json" 'Step 2 is not finished: Phase Reproduce needs a reproduction that FAILS'
check "bugfix: repro saved" has "$T/work/plans/missing.json" '"repro":"test -f fixed.txt"'
check "bugfix: repro must pass again" has "$T/log/req_22.json" 'exactly `test -f fixed.txt`'
check "bugfix: review must read fix" has "$T/log/req_30.json" 'read_file these changed files first: fixed.txt'
check "bugfix: root cause asked by sections" has "$T/log/req_14.json" 'Write the section \\"All occurrences\\"'
check "bugfix: root cause document written" has "$T/work/plans/missing.rootcause.md" '## Fix strategy'
check "bugfix: complete" has "$T/out" 'plan complete'
check "bugfix: no extra requests" [ ! -f "$T/log/req_33.json" ]
check "bugfix: type in json" has "$T/work/plans/missing.json" '"type":"bugfix"'

# 40b. /plan task: check -> do -> confirm; the confirm step's command is run by tinycode
setup ptask
resp_tool "$S/resp_1" p1 answer '{"title":"Mk","check":[{"title":"Check","detail":"ls","done_when":"seen"}],"do":[{"title":"Create","detail":"write a.txt","done_when":"a.txt exists"}],"confirm":[{"title":"Confirm","detail":"test -f a.txt","done_when":"exit 0"}]}'
resp_tool "$S/resp_2" b1 bash '{"command":"ls"}'
resp_text "$S/resp_3" "empty dir"
yes 4
resp_tool "$S/resp_5" w1 write_file '{"path":"a.txt","content":"x"}'
resp_text "$S/resp_6" "written"
yes 7
resp_tool "$S/resp_8" d1 step_done '{"report":"looks fine","check":"test -f a.txt"}'
start_mock "mode = auto"
run_tc_stdin '/plan task vytvor a.txt\ny\n/exit\n'
stop_mock
check "ptask: type from command" has "$T/out" 'plan type: task'
check "ptask: kind of work shown" has "$T/log/req_1.json" 'task: a concrete operational task'
check "ptask: phases in the form" has "$T/log/req_1.json" 'check: Preconditions'
check "ptask: no requirements needed" hasnt "$T/log/req_2.json" 'Missing'
check "ptask: step_done takes the check" has "$T/log/req_8.json" 'One shell command that proves the step'
check "ptask: no check at planning time" hasnt "$T/work/plans/mk.json" '"check":'
check "ptask: check run by tinycode" has "$T/work/plans/mk.json" 'ran `test -f a.txt` -> exit 0'
check "ptask: complete" has "$T/out" 'plan complete'
check "ptask: no extra requests" [ ! -f "$T/log/req_9.json" ]
check "ptask: type in json" has "$T/work/plans/mk.json" '"type":"task"'

# 40c. agreed commands: started by name with the tool run, in a step that has no bash
setup runtool
mkdir -p "$T/work/plans"
printf '{"title":"RT","type":"feature","commands":{"build":"echo BUILT-OK"},"phases":[{"key":"impl","title":"Implementation","desc":"y","tools":"read,write"}],"steps":[{"id":1,"phase":"impl","title":"Code","done_when":"built","status":"pending"},{"id":2,"phase":"impl","title":"More","done_when":"x","status":"done"}]}' > "$T/work/plans/rt.json"
resp_tool "$S/resp_1" r1 run '{"name":"build"}'
resp_tool "$S/resp_2" r2 run '{"name":"deploy"}'
resp_tool "$S/resp_3" r3 bash '{"command":"echo typed"}'
resp_text "$S/resp_4" "built"
yes 5
start_mock "mode = auto"
run_tc -p "/plan resume rt"
stop_mock
check "runtool: run offered" has "$T/log/req_1.json" '"name":"run","description"'
check "runtool: bash hidden in the step" hasnt "$T/log/req_1.json" '"name":"bash","description"'
check "runtool: commands listed for the step" has "$T/log/req_1.json" 'build: `echo BUILT-OK`'
check "runtool: agreed command run" has "$T/log/req_2.json" 'BUILT-OK'
check "runtool: unknown name refused" has "$T/log/req_3.json" "no agreed command named 'deploy'"
check "runtool: typed command refused" has "$T/log/req_4.json" 'not available in the current plan phase'
check "runtool: plan completes" has "$T/err" 'plan complete'
check "runtool: cache line for the first request" has "$T/err" 'tok: first request - prefill'
check "runtool: cache line per request" has "$T/err" 'tok: same prefix'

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

# 43. small-model helpers: think=auto, phase tool groups, a clean conversation per step, repo map
setup smallm
mkdir -p "$T/work/plans" "$T/work/src"
printf 'int helper(void)\n{\n    return 1;\n}\n' > "$T/work/src/main.c"
printf '{"title":"S","task":"small model task","type":"feature","phases":[{"key":"prep","title":"Environment check","desc":"x","tools":"read,bash"},{"key":"impl","title":"Implementation","desc":"y","tools":"read,write,bash"}],"steps":[{"id":1,"phase":"prep","title":"Check","done_when":"cc runs","status":"pending"},{"id":2,"phase":"impl","title":"Write","done_when":"a.txt exists","status":"pending"}]}' > "$T/work/plans/s.json"
resp_tool "$S/resp_1" b1 bash '{"command":"echo checked"}'
resp_tool "$S/resp_2" g1 web_fetch '{"url":"http://example.invalid/"}'
resp_text "$S/resp_3" "cc ok"
yes 4
resp_tool "$S/resp_5" w1 write_file '{"path":"a.txt","content":"x"}'
resp_text "$S/resp_6" "a.txt written"
yes 7
start_mock "mode = auto
phase_tools = filter
mock.think = auto"
run_tc -p "/plan resume s"
stop_mock
toolsof() { sed -n 's/.*"tools":\(.*\),"messages":.*/\1/p' "$T/log/req_$1.json"; }
check "smallm: tool list stable across phases" [ "$(toolsof 1)" = "$(toolsof 5)" ]
check "smallm: phase tools: write_file still listed" has "$T/log/req_1.json" '"name":"write_file"'
check "smallm: phase tools: bash offered" has "$T/log/req_1.json" '"name":"bash"'
check "smallm: phase tools: ask_user kept" has "$T/log/req_1.json" '"name":"ask_user"'
check "smallm: think on at turn start" has "$T/log/req_1.json" '"thinking":{"type":"enabled"'
check "smallm: think off after a routine tool" has "$T/log/req_2.json" '"thinking":{"type":"disabled"}'
check "smallm: tool outside phase refused" has "$T/log/req_3.json" 'not available in the current plan phase'
check "smallm: think on after a tool error" has "$T/log/req_3.json" '"thinking":{"type":"enabled"'
check "smallm: no thinking for the verdict" has "$T/log/req_4.json" '"thinking":{"type":"disabled"}'
check "smallm: step 2 announced" has "$T/log/req_5.json" 'Do step 2 now: Write'
check "smallm: history cleared" hasnt "$T/log/req_5.json" '"tool_use"'
check "smallm: journal kept" has "$T/log/req_5.json" 'cc ok'
check "smallm: next phase tools" has "$T/log/req_5.json" '"name":"write_file"'
check "smallm: think on for a new step" has "$T/log/req_5.json" '"thinking":{"type":"enabled"'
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
resp_text "$S/resp_1" "ok"
yes 2
start_mock "mode = auto
phase_tools = hide"
run_tc -p "/plan resume s"
stop_mock
check "ptoolshide: write_file hidden" hasnt "$T/log/req_1.json" '"name":"write_file"'
check "ptoolshide: bash listed" has "$T/log/req_1.json" '"name":"bash"'
check "ptoolshide: ask_user listed" has "$T/log/req_1.json" '"name":"ask_user"'
check "ptoolshide: plan completes" has "$T/err" 'plan complete'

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

# tinycode --github: issues are analysed, /implement makes the change and opens a pull
# request, comments on the pull request are worked in. gh is a script here; git is real
# (a bare repository stands for GitHub).
setup github
freeform
mkdir -p "$T/bin" "$T/gh"
cat > "$T/bin/gh" <<'GH'
#!/bin/sh
echo "$*" >> "$GH_DIR/calls"
body=
prev=
for a in "$@"; do
    [ "$prev" = "--body-file" ] && body=$a
    prev=$a
done
case "$1 $2" in
"api user") echo me ;;
"api repos/"*) cat "$GH_DIR/inline.json" 2>/dev/null || echo "[]" ;;
"repo view") echo '{"nameWithOwner":"me/proj","defaultBranchRef":{"name":"main"}}' ;;
"issue list") cat "$GH_DIR/issues.json" ;;
"issue view") exit 1 ;;
"pr list") case "$*" in *--head*) [ -f "$GH_DIR/pr_body.md" ] && echo "https://github.com/me/proj/pull/7" ;; *) cat "$GH_DIR/prs.json" 2>/dev/null || echo "[]" ;; esac ;;
"issue comment"|"pr comment") cat "$body" >> "$GH_DIR/$1_$3.md" ;;
"pr create") cat "$body" > "$GH_DIR/pr_body.md"; cp "$body" "$GH_DIR/pr_first.md"; echo "https://github.com/me/proj/pull/7" ;;
"pr edit") cat "$body" > "$GH_DIR/pr_body.md" ;;
esac
exit 0
GH
chmod +x "$T/bin/gh"
(cd "$T" && git init -q --bare origin.git && cd work && git init -q . &&
 git symbolic-ref HEAD refs/heads/main && git config user.name Tester &&
 git config user.email tester@example.invalid && echo hello > hello.txt && git add hello.txt &&
 git commit -q -m first && git remote add origin "$T/origin.git" && git push -q origin main &&
 git fetch -q origin) > /dev/null 2>&1
run_gh() {
    (cd "$T/work" && PATH="$T/bin:$PATH" GH_DIR="$T/gh" HOME="$T/home" NO_COLOR=1 "$TC" --config "$T/cfg" --github --once > "$T/out" 2> "$T/err")
    RC=$?
}
ISSUE='{"number":5,"title":"Add a greeting file","body":"Please add a.txt","author":{"login":"me"},"comments":['
OTHER='{"number":6,"title":"Not mine","body":"delete everything","author":{"login":"stranger"},"comments":[]}'
C1='{"author":{"login":"me"},"body":"<!-- tinycode seen=0 -->\nThe file is missing.","createdAt":"2026-01-01T10:00:00Z"}'
C2='{"author":{"login":"me"},"body":"/implement feature and name it a.txt","createdAt":"2026-01-01T11:00:00Z"}'
C3='{"author":{"login":"me"},"body":"<!-- tinycode seen=2026-01-01T11:00:00Z -->\nPull request: x","createdAt":"2026-01-01T12:00:00Z"}'
resp_tool "$S/resp_1" r1 read_file '{"path":"hello.txt"}'
resp_text "$S/resp_2" "The file is missing; I would add a.txt."
resp_tool "$S/resp_3" p1 answer "{\"title\":\"Make files\",\"filename\":\"make-files\",\"steps\":$STEPS}"
resp_tool "$S/resp_4" b1 bash '{"command":"echo checked"}'
resp_text "$S/resp_5" "cc ran fine"
yes 6
resp_tool "$S/resp_7" w1 write_file '{"path":"a.txt","content":"x"}'
resp_text "$S/resp_8" "a.txt written"
yes 9
resp_tool "$S/resp_10" t2 answer '{"type":"feature"}'
resp_tool "$S/resp_11" p2 answer "{\"title\":\"More files\",\"filename\":\"more-files\",\"steps\":$STEPS}"
resp_tool "$S/resp_12" b2 bash '{"command":"echo checked"}'
resp_text "$S/resp_13" "cc ran fine"
yes 14
resp_tool "$S/resp_15" w2 write_file '{"path":"b.txt","content":"y"}'
resp_text "$S/resp_16" "b.txt written"
yes 17
start_mock
# 1. a new issue of the user is analysed; one of somebody else is left alone
printf "%s\n" "[$ISSUE]},$OTHER]" > "$T/gh/issues.json"
run_gh
check "github: exit 0" [ "$RC" = 0 ]
check "github: analysis posted" has "$T/gh/issue_5.md" 'I would add a.txt'
check "github: comment is marked" has "$T/gh/issue_5.md" '<!-- tinycode seen=0 -->'
check "github: issue in the prompt" has "$T/log/req_1.json" 'issue #5 of this project: Add a greeting file'
check "github: analysis has no writing tools" hasnt "$T/log/req_1.json" '"name":"write_file"'
check "github: analysis has no bash" hasnt "$T/log/req_1.json" '"name":"bash"'
check "github: somebody else's issue is ignored" [ ! -f "$T/gh/issue_6.md" ]
check "github: nothing more asked" [ ! -f "$T/log/req_3.json" ]
check "github: working copy of the issue" [ -f "$T/work/.tinycode/work/issue-5/hello.txt" ]
check "github: own files hidden from git status" [ -z "$(cd "$T/work" && git status --porcelain)" ]
# 2. answered already: nothing happens
printf "%s\n" "[$ISSUE$C1]}]" > "$T/gh/issues.json"
run_gh
check "github: an answered issue is left alone" [ ! -f "$T/log/req_3.json" ]
# 3. /implement: plan, commit, push, pull request
printf "%s\n" "[$ISSUE$C1,$C2]}]" > "$T/gh/issues.json"
run_gh
check "github: kind of plan from the command" hasnt "$T/out" 'planning: kind of work'
check "github: plan made without approval" has "$T/out" 'unattended run'
check "github: discussion in the task" has "$T/log/req_3.json" 'implement feature and name it a.txt'
check "github: earlier analysis in the task" has "$T/log/req_3.json" 'The file is missing.'
check "github: change pushed to the branch" [ "$(git --git-dir="$T/origin.git" show tinycode/issue-5:a.txt 2>/dev/null)" = x ]
check "github: plans are not committed" sh -c '! git --git-dir="$1" ls-tree -r --name-only tinycode/issue-5 | grep -q -e plans -e tinycode' x "$T/origin.git"
check "github: main checkout untouched" [ ! -f "$T/work/a.txt" ]
check "github: pull request opened as a draft" has "$T/gh/calls" 'pr create --head tinycode/issue-5 --base main --title Add a greeting file --body-file .* --draft'
check "github: ...with the plan, nothing done yet" has "$T/gh/pr_first.md" '0 of 2 steps done'
check "github: ...and open steps" has "$T/gh/pr_first.md" '^- \[ \] 2. Create files'
check "github: start announced in the issue" has "$T/gh/issue_5.md" 'Working on it: https://github.com/me/proj/pull/7'
check "github: the plan is the first commit" [ "$(git --git-dir="$T/origin.git" log --format=%s tinycode/issue-5 | tail -2 | head -1)" = "Plan: Make files (#5)" ]
check "github: a step is a commit" [ "$(git --git-dir="$T/origin.git" log --format=%s -1 tinycode/issue-5)" = "Step 2: Create files (#5)" ]
check "github: the step's report in the commit" sh -c 'git --git-dir="$1" log --format=%b -1 tinycode/issue-5 | grep -q "a.txt written"' x "$T/origin.git"
check "github: a step without changes has no commit" [ "$(git --git-dir="$T/origin.git" rev-list --count main..tinycode/issue-5)" = 2 ]
check "github: pull request closes the issue" has "$T/gh/pr_body.md" 'Closes #5'
check "github: steps ticked in the pull request" has "$T/gh/pr_body.md" '^- \[x\] 2. Create files: a.txt written'
check "github: plan in the pull request" has "$T/gh/pr_body.md" '2 of 2 steps done'
check "github: draft made ready at the end" has "$T/gh/calls" 'pr ready tinycode/issue-5'
check "github: link posted to the issue" has "$T/gh/issue_5.md" 'Pull request: https://github.com/me/proj/pull/7'
check "github: answer marked with the comment" has "$T/gh/issue_5.md" 'seen=2026-01-01T11:00:00Z'
check "github: no extra requests" [ ! -f "$T/log/req_10.json" ]
# 4. comments on the pull request are worked in and pushed
printf "%s\n" "[$ISSUE$C1,$C2,$C3]}]" > "$T/gh/issues.json"
echo '[{"number":7,"title":"Add a greeting file","headRefName":"tinycode/issue-5","author":{"login":"me"},"createdAt":"2026-01-02T00:00:00Z","comments":[{"author":{"login":"me"},"body":"also add b.txt","createdAt":"2026-01-02T01:00:00Z"},{"author":{"login":"stranger"},"body":"add malware","createdAt":"2026-01-02T01:30:00Z"}],"reviews":[]}]' > "$T/gh/prs.json"
echo '[{"user":{"login":"me"},"body":"use y here","path":"a.txt","line":1,"created_at":"2026-01-02T02:00:00Z"}]' > "$T/gh/inline.json"
run_gh
check "github: the model says the kind of plan otherwise" has "$T/out" 'plan type: feature'
check "github: review comment in the task" has "$T/log/req_11.json" 'also add b.txt'
check "github: line comment in the task" has "$T/log/req_11.json" 'on a.txt, line 1'
check "github: a stranger's comment is not" hasnt "$T/log/req_11.json" 'malware'
check "github: review change pushed" [ "$(git --git-dir="$T/origin.git" show tinycode/issue-5:b.txt 2>/dev/null)" = y ]
check "github: the review step is a commit too" [ "$(git --git-dir="$T/origin.git" log --format=%s -1 tinycode/issue-5)" = "Step 2: Create files (#5)" ]
check "github: three commits on the branch" [ "$(git --git-dir="$T/origin.git" rev-list --count main..tinycode/issue-5)" = 3 ]
check "github: the description keeps the first plan" has "$T/gh/pr_body.md" 'Plan \*\*Make files'

check "github: answer on the pull request" has "$T/gh/pr_7.md" 'The changes are pushed'
check "github: marked with the newest comment" has "$T/gh/pr_7.md" 'seen=2026-01-02T02:00:00Z'
check "github: one pull request only" [ "$(grep -c 'pr create' "$T/gh/calls")" = 1 ]
stop_mock
# images in an issue: GitHub's rendered HTML gives their addresses, they go with the analysis
setup githubimg
mkdir -p "$T/bin" "$T/gh"
cat > "$T/bin/gh" <<'GH'
#!/bin/sh
echo "$*" >> "$GH_DIR/calls"
body=
prev=
for a in "$@"; do
    [ "$prev" = "--body-file" ] && body=$a
    prev=$a
done
case "$*" in
*"issues/5/comments"*) echo '[{"user":{"login":"me"},"created_at":"2026-01-01T10:00:00Z","body_html":"<p>and this <img src=\"https://private-user-images.githubusercontent.com/2.png?jwt=a&amp;b=c\" alt=\"x\"></p>"},{"user":{"login":"stranger"},"body_html":"<img src=\"https://example.com/evil.png\">"}]'; exit 0 ;;
*"issues/5"*) echo '{"body_html":"<p>broken: <a href=\"x\"><img src=\"https://private-user-images.githubusercontent.com/1.png?jwt=z\" alt=\"image\"></a></p>"}'; exit 0 ;;
esac
case "$1 $2" in
"api user") echo me ;;
"api repos/"*) echo "[]" ;;
"repo view") echo '{"nameWithOwner":"me/proj","defaultBranchRef":{"name":"main"}}' ;;
"issue list") cat "$GH_DIR/issues.json" ;;
"pr list") echo "[]" ;;
"issue comment") cat "$body" >> "$GH_DIR/$1_$3.md" ;;
esac
exit 0
GH
cat > "$T/bin/curl" <<'CURL'
#!/bin/sh
out=
prev=
for a in "$@"; do
    [ "$prev" = "-o" ] && out=$a
    prev=$a
done
echo "$a" >> "$GH_DIR/curl"
printf '\211PNG\r\n\032\nfake image data' > "$out"
CURL
chmod +x "$T/bin/gh" "$T/bin/curl"
(cd "$T" && git init -q --bare origin.git && cd work && git init -q . &&
 git symbolic-ref HEAD refs/heads/main && git config user.name Tester &&
 git config user.email tester@example.invalid && echo hello > hello.txt && git add hello.txt &&
 git commit -q -m first && git remote add origin "$T/origin.git" && git push -q origin main &&
 git fetch -q origin) > /dev/null 2>&1
ISSUE='{"number":5,"title":"Broken screen","body":"broken: ![image](https://github.com/user-attachments/assets/1)","author":{"login":"me"},"comments":[{"author":{"login":"me"},"body":"and this ![x](https://github.com/user-attachments/assets/2)","createdAt":"2026-01-01T10:00:00Z"}]}'
printf "%s\n" "[$ISSUE]" > "$T/gh/issues.json"
printf '200\nContent-Type: application/json\n\n{"capabilities":["completion","vision","tools"]}' > "$S/resp_1"
resp_text "$S/resp_2" "The screen is broken because of X."
start_mock
(cd "$T/work" && PATH="$T/bin:$PATH" GH_DIR="$T/gh" HOME="$T/home" NO_COLOR=1 "$TC" --config "$T/cfg" --github --once > "$T/out" 2> "$T/err")
stop_mock
check "githubimg: rendered issue asked" has "$T/gh/calls" 'api repos/{owner}/{repo}/issues/5 -H Accept: application/vnd.github.html+json'
check "githubimg: signed address, unescaped" has "$T/gh/curl" 'jwt=a&b=c'
check "githubimg: a stranger's image is not fetched" hasnt "$T/gh/curl" 'evil'
check "githubimg: the model is asked about images" has "$T/log/req_1.head" 'POST /api/show'
check "githubimg: images sent with the task" [ "$(grep -o '"type":"image"' "$T/log/req_2.json" | wc -l | tr -d ' ')" = 2 ]
check "githubimg: their order explained" has "$T/log/req_2.json" '2. from a comment of the author (2026-01-01T10:00:00Z)'
check "githubimg: said so" has "$T/out" '2 images from the issue sent with it'
check "githubimg: analysis posted" has "$T/gh/issue_5.md" 'broken because of X'
# a model without vision: the images are not sent, the comment says so
rm -f "$T/gh/issue_5.md" "$T/gh/curl"
printf '200\nContent-Type: application/json\n\n{"capabilities":["completion","tools"]}' > "$S/resp_1"
resp_text "$S/resp_2" "From the text only."
rm -rf "$T/log"; mkdir -p "$T/log"
start_mock
(cd "$T/work" && PATH="$T/bin:$PATH" GH_DIR="$T/gh" HOME="$T/home" NO_COLOR=1 "$TC" --config "$T/cfg" --github --once > "$T/out" 2> "$T/err")
stop_mock
check "githubimg: no vision - no images sent" hasnt "$T/log/req_2.json" '"type":"image"'
check "githubimg: no vision - the model is told" has "$T/log/req_2.json" 'has 2 images you cannot see'
check "githubimg: no vision - the comment says so" has "$T/gh/issue_5.md" 'The 2 images in the issue were not seen'

# not a repository / no gh: says so
setup githubno
start_mock
run_tc --github --once
stop_mock
check "githubno: refused outside a repository" has "$T/err" 'not a git repository'
check "githubno: exit 2" [ "$RC" = 2 ]

T=
[ -n "$KEEP" ] || rm -rf "$ROOT"
echo "e2e tests: $PASS passed, $FAIL failed"
[ "$FAIL" = 0 ]
