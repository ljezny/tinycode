#!/bin/sh
# live.sh - tests against real endpoints (network required).
#   OLLAMA_URL   (default http://192.168.182.134:11434)
#   OLLAMA_MODEL (default qwen3.6:35b-a3b-coding-nvfp4)
#   ANTHROPIC_API_KEY  enables a real Anthropic request
# Unreachable endpoints are reported as SKIP, not failures.

abspath() { (cd "$(dirname "$1")" && echo "$(pwd)/$(basename "$1")"); }
TC=$(abspath "$1")
URL=${OLLAMA_URL:-http://192.168.182.134:11434}
MODEL=${OLLAMA_MODEL:-qwen3.6:35b-a3b-coding-nvfp4}
W=$(mktemp -d /tmp/tc_live.XXXXXX)
PASS=0
FAIL=0
SKIP=0
ok()   { PASS=$((PASS + 1)); echo "  ok   $1"; }
bad()  { FAIL=$((FAIL + 1)); echo "  FAIL $1"; }
skip() { SKIP=$((SKIP + 1)); echo "  skip $1"; }

echo "live tests ($TC)"
mkdir -p "$W/home"
CFG=$W/cfg
cat > "$CFG" <<EOF
ollama.base_url = $URL
ollama.model = $MODEL
EOF
run() { (cd "$W" && HOME="$W/home" NO_COLOR=1 "$TC" --config "$CFG" "$@"); }

# 1. TLS handshake + HTTP over TLS to api.anthropic.com
if run --selftest-tls > "$W/tls.out" 2>&1 && grep -q "OK: HTTP" "$W/tls.out"; then
    ok "TLS to api.anthropic.com ($(grep 'TLS backend' "$W/tls.out" | cut -d' ' -f3), $(grep -o 'in [0-9]* ms' "$W/tls.out"))"
elif grep -q "none" "$W/tls.out"; then
    skip "TLS (built with TLS=none)"
else
    bad "TLS to api.anthropic.com"; cat "$W/tls.out"
fi

# 2. Ollama
if run --profile ollama -p /models > "$W/models.out" 2> "$W/models.err"; then
    ok "ollama: /models lists $(wc -l < "$W/models.out" | tr -d ' ') models"
    if grep -q "^$MODEL\$" "$W/models.out"; then
        echo "the secret word is pineapple" > "$W/secret.txt"
        run --profile ollama -p "Read secret.txt with the read_file tool and answer with only the secret word." > "$W/a.out" 2> "$W/a.err"
        if grep -qi pineapple "$W/a.out" && grep -q "read_file" "$W/a.err"; then
            ok "ollama: tool use (read_file) end-to-end"
        else
            bad "ollama: tool use"; cat "$W/a.out" "$W/a.err"
        fi
        printf 'VALUE = 1\n' > "$W/conf.txt"
        run --profile ollama --mode auto -p "In conf.txt change VALUE = 1 to VALUE = 2 using edit_file. Then reply 'done'." > "$W/b.out" 2> "$W/b.err"
        if grep -q "VALUE = 2" "$W/conf.txt"; then
            ok "ollama: edit_file end-to-end"
        else
            bad "ollama: edit_file"; cat "$W/b.out" "$W/b.err" "$W/conf.txt"
        fi
        run --profile ollama --mode auto -p "/goal Create a file named answer.txt containing the result of 6*7 (just the number)." > "$W/c.out" 2> "$W/c.err"
        if grep -q 42 "$W/answer.txt" 2>/dev/null && grep -q "goal done" "$W/c.err"; then
            ok "ollama: /goal end-to-end"
        else
            bad "ollama: /goal"; cat "$W/c.out" "$W/c.err"
        fi
        mkdir -p "$W/plantest" && printf 'int add(int a, int b) { return a - b; }\n' > "$W/plantest/math.c"
        (cd "$W/plantest" && HOME="$W/home" NO_COLOR=1 "$TC" --config "$CFG" --profile ollama -p "/plan Fix the bug in math.c (add should add)." > "$W/p.out" 2> "$W/p.err")
        if ls "$W/plantest/plans/"*.md > /dev/null 2>&1 && grep -q "a - b" "$W/plantest/math.c"; then
            ok "ollama: /plan wrote $(cd "$W/plantest/plans" && ls) without touching code"
        else
            bad "ollama: /plan"; cat "$W/p.out" "$W/p.err"
        fi
        mkdir -p "$W/home/.tinycode/skills/codeword"
        printf -- '---\nname: codeword\ndescription: Tells the team codeword when asked for it\n---\nThe team codeword is ZEBRA-42. Reply with it.\n' > "$W/home/.tinycode/skills/codeword/SKILL.md"
        run --profile ollama -p "What is the team codeword? Use the matching skill." > "$W/s.out" 2> "$W/s.err"
        if grep -q "ZEBRA-42" "$W/s.out" && grep -q "skill(codeword)" "$W/s.err"; then
            ok "ollama: skill loaded via tool"
        else
            bad "ollama: skill"; cat "$W/s.out" "$W/s.err"
        fi
        rm -rf "$W/home/.tinycode/skills"
        python3 -c "
import zlib,struct
w=h=64
raw=b''.join(b'\\x00'+b''.join(b'\\x00\\x00\\xff' if x<32 else b'\\xff\\xff\\x00' for x in range(w)) for y in range(h))
c=lambda t,d: struct.pack('>I',len(d))+t+d+struct.pack('>I',zlib.crc32(t+d)&0xffffffff)
open('$W/split colors.png','wb').write(b'\\x89PNG\\r\\n\\x1a\\n'+c(b'IHDR',struct.pack('>IIBBBBB',w,h,8,2,0,0,0))+c(b'IDAT',zlib.compress(raw))+c(b'IEND',b''))
" 2>/dev/null
        if [ -f "$W/split colors.png" ]; then
            run --profile ollama -p "Which two colors are in @'split colors.png'? Answer with just the two color names." > "$W/v.out" 2> "$W/v.err"
            if grep -qi blue "$W/v.out" && grep -qi yellow "$W/v.out"; then
                ok "ollama: vision (image in prompt)"
            else
                bad "ollama: vision"; cat "$W/v.out" "$W/v.err"
            fi
        else
            skip "ollama: vision (python3 needed to generate the test image)"
        fi
    else
        skip "ollama: model $MODEL not installed"
    fi
else
    skip "ollama at $URL unreachable: $(head -1 "$W/models.err")"
fi

# 3. Anthropic (only with a key)
if [ -n "$ANTHROPIC_API_KEY" ]; then
    if run --profile anthropic -p "Reply with exactly: pong" > "$W/an.out" 2> "$W/an.err" &&
       grep -qi pong "$W/an.out"; then
        ok "anthropic: real request"
        if [ -f "$W/split colors.png" ]; then
            run --profile anthropic -p "Which two colors are in @'split colors.png'? Answer with just the two color names." > "$W/av.out" 2> "$W/av.err"
            if grep -qi blue "$W/av.out" && grep -qi yellow "$W/av.out"; then
                ok "anthropic: vision (image in prompt)"
            else
                bad "anthropic: vision"; cat "$W/av.out" "$W/av.err"
            fi
        fi
    else
        bad "anthropic: real request"; cat "$W/an.out" "$W/an.err"
    fi
else
    skip "anthropic: ANTHROPIC_API_KEY not set"
fi

rm -rf "$W"
echo "live tests: $PASS passed, $FAIL failed, $SKIP skipped"
[ "$FAIL" = 0 ]
