# tinycode — plán

Minimalistický agent pro kódování ve stylu Claude Code, napsaný v čistém C.
Cíl: jeden malý binární soubor, který jde přeložit na moderním Macu/Linuxu
i na PowerPC iMacu G4 (Mac OS X 10.4 Tiger / 10.5 Leopard, GCC 4.0/4.2).

---

## 1. Hlavní rozhodnutí

| Oblast | Rozhodnutí | Proč |
|---|---|---|
| Jazyk | C99 podmnožina (`-std=gnu99`), žádné VLA, žádné `_Generic`, žádné atomiky | GCC 4.0 na Tigeru zvládá C99 jen zčásti |
| OS API | jen POSIX (sockety, `fork/exec`, `poll`, `termios`, `opendir`) | běží všude: macOS, Linux, BSD, Tiger |
| Build | ruční `Makefile`, žádný autotools/cmake | Tiger nemá moderní cmake |
| Závislosti | všechny zavendorované v `vendor/`, žádné systémové kromě libc | na G4 nic nedoinstalujete |
| TLS | vlastní abstrakce `tls.h` + backendy: **BearSSL** (výchozí, vendorovaný), **OpenSSL** (volitelně pro moderní stroje) | systémový SecureTransport na 10.4 umí jen TLS 1.0 → API ho odmítne |
| JSON | vlastní malý parser/builder (~600 řádků) | potřebujeme jen to, co posílá/vrací Messages API |
| API | **jeden protokol: Anthropic Messages API** (`/v1/messages`, SSE). Provider = jen *endpoint profil* (base URL, klíč, model). Anthropic přes HTTPS, **Ollama přes čisté HTTP v LAN** — Ollama ≥ 0.14 umí `/v1/messages` nativně | jeden klient, žádné překládání formátů; Ollama na G4 nepotřebuje TLS vůbec |
| Interní formát | přímo Anthropic content bloky (`text`, `thinking`, `tool_use`, `tool_result`) | posíláme je beze změny |

**Ověřeno:** `api.anthropic.com` akceptuje TLS 1.2 s
`ECDHE-ECDSA-AES128-GCM-SHA256` (P-256). BearSSL to umí kompletně → G4 se
připojí přímo, bez proxy.

---

## 2. Architektura (vrstvy)

```
┌──────────────────────────────────────────────┐
│ main.c        REPL, slash příkazy, /goal      │
├──────────────────────────────────────────────┤
│ agent.c       agentní smyčka, historie zpráv │
│ tools/*.c     bash, read, write, edit, ls,   │
│               grep, glob                     │
│ perm.c        povolování akcí (ask/auto)     │
├──────────────────────────────────────────────┤
│ llm.c         Messages API klient, SSE → cb   │
│ profiles.c    endpointy: anthropic, ollama…   │
├──────────────────────────────────────────────┤
│ http.c        HTTP/1.1, chunked, SSE          │
│               (http:// i https://)            │
├──────────────────────────────────────────────┤
│ tls.h  ──┬── tls_bearssl.c  (G4, výchozí)    │
│          └── tls_openssl.c  (volitelný)      │
├──────────────────────────────────────────────┤
│ net.c         TCP connect, timeouty (poll)    │
│ compat.c      strndup, getline, … pro Tiger   │
│ json.c  buf.c  util.c                         │
└──────────────────────────────────────────────┘
```

### Struktura repozitáře

```
tinycode/
  Makefile
  src/
    main.c  repl.c  commands.c  agent.c
    llm.c  llm.h  profiles.c
    http.c  net.c   tls.h  tls_bearssl.c  tls_openssl.c
    json.c  json.h  buf.c  buf.h  compat.c  compat.h
    perm.c  config.c  term.c  linenoise.c(vendored)
    tools/ tool_bash.c tool_read.c tool_write.c tool_edit.c
           tool_ls.c   tool_grep.c tool_glob.c  tools.h
  vendor/bearssl/          (BearSSL 0.6, MIT)
  certs/cacert.pem         (Mozilla CA bundle, nebo jen potřebné rooty)
  tests/                   unit testy json/http/sse/edit
```

---

## 3. Komponenty podrobně

### 3.1 compat vrstva (`compat.h/.c`)
- Tiger chybí: `strndup`, `getline`, `strnlen`, `dprintf` → vlastní implementace.
- `MSG_NOSIGNAL` neexistuje na macOS → `SO_NOSIGPIPE` / ignorovat `SIGPIPE`.
- Endianita: nikde nepředpokládat little-endian (BearSSL to řeší sám; my nic binárního neparsujeme).
- Detekce přes `#ifdef __APPLE__`, `__ppc__`, `__BIG_ENDIAN__`; makra `TC_HAVE_*` v Makefile.

### 3.2 TLS abstrakce (`tls.h`)
```c
typedef struct tls_conn tls_conn;
int   tls_global_init(const char *ca_path);   /* načte CA, seed RNG */
tls_conn *tls_connect(int fd, const char *host, char *err, size_t errlen);
long  tls_read (tls_conn *c, void *buf, size_t n);
long  tls_write(tls_conn *c, const void *buf, size_t n);
void  tls_close(tls_conn *c);
```
- **BearSSL backend:** `br_ssl_client_init_full`, trust anchors z PEM načtené za
  běhu (`br_pem_decoder` + `br_x509_decoder`), I/O přes `br_sslio_*` nad
  socketem, SNI = host. Entropie z `/dev/urandom` (na Tigeru je).
- **OpenSSL backend:** pro moderní stroje, `make TLS=openssl`.
- Volitelně `TLS=none` + `TINYCODE_PROXY=http://host:port` — fallback přes
  stunnel/proxy na jiném stroji, kdyby něco selhalo.
- **Hodiny:** ověření certifikátu potřebuje správný čas. Starý G4 s mrtvou PRAM
  baterkou má rok 1970/2001 → při chybě validace vypsat srozumitelnou hlášku
  („zkontroluj datum“), případně `--insecure-time` pro BearSSL (vlastní
  časový zdroj `br_x509_minimal_set_time`).

### 3.3 HTTP klient (`http.c`)
- Jen co potřebujeme: `POST`, `Host`, `Content-Length`, keep-alive
  (opakované requesty v agentní smyčce šetří TLS handshake — na G4 ~100–300 ms).
- Odpověď: status line, hlavičky, `Transfer-Encoding: chunked`.
- SSE parser: řádky `event:` / `data:`, prázdný řádek = konec události,
  callback `on_event(type, data_json)`.
- Retry s backoffem na 429/529/5xx a na přerušené spojení.

### 3.4 JSON (`json.c`)
- Parser do stromu (`json_value`: null/bool/number/string/array/object),
  arena alokace → uvolnění jedním `free`.
- Builder do `buf_t` se správným escapováním (UTF-8 průchozí, `\uXXXX` pro
  control chars). Výstupy z `bash` mohou obsahovat nevalidní UTF-8 →
  sanitizovat (nahradit `U+FFFD`), jinak API vrátí 400.

### 3.5 LLM klient (`llm.c`) — jeden protokol pro všechny
- `POST {base_url}/v1/messages`, hlavičky `x-api-key`,
  `anthropic-version: 2023-06-01`, `content-type: application/json`, `stream: true`.
- SSE události: `message_start` (usage), `content_block_start`
  (`text` / `thinking` / `tool_use`), `content_block_delta`
  (`text_delta` → hned tisknout, `thinking_delta` → tisknout šedě / skrýt,
  `input_json_delta` → akumulovat a na `content_block_stop` naparsovat),
  `message_delta` (`stop_reason`, usage), `ping`, `error`.
- `thinking` bloky (vč. `signature`) se vrací zpět v historii beze změny —
  Anthropic to při tool use s thinkingem vyžaduje.
```c
typedef struct {
  void (*on_text)(void *ud, const char *s, size_t n);
  void (*on_thinking)(void *ud, const char *s, size_t n);
  void (*on_block_done)(void *ud, json_value *block); /* hotový content blok */
  void (*on_done)(void *ud, const char *stop_reason, const usage_t *u);
} llm_cb;
int llm_send(const profile_t *p, const request_t *req, const llm_cb *cb, void *ud);
```

### 3.5a Endpoint profily (`profiles.c`)
| Profil | base_url | klíč | poznámky |
|---|---|---|---|
| `anthropic` | `https://api.anthropic.com` | `ANTHROPIC_API_KEY` | prompt caching (`cache_control: ephemeral` na system + tools + poslední zprávu) |
| `ollama` | `http://192.168.182.134:11434` | libovolný (`ollama`) | bez TLS; `/models` přes `GET /api/tags` |

- Přepínání: `--profile`, `/profile`, nebo `/model ollama:<model>`.
- Rozdíly profilů jsou jen příznaky: `supports_cache_control`,
  `supports_thinking`, `default_model`, `max_tokens`.

**Ověřeno na `192.168.182.134` (Ollama 0.40.16, 30. 11. 2026):**
- modely: `qwen3.6:35b-a3b-coding-nvfp4` (coding), `qwen3.8:27b-mlx`
- `/api/tags`, `/api/chat` i **`/v1/messages`** fungují, SSE stream má stejný
  tvar jako u Anthropicu (`thinking` → `tool_use` s `input_json_delta`)
- tool calling funguje spolehlivě; studený start modelu ~18 s, pak rychlé
- Záloha: nativní `/api/chat` (NDJSON) jen kdyby `/v1/messages` v nějaké
  verzi Ollamy chybělo — zatím neimplementovat.

### 3.6 Agentní smyčka (`agent.c`)
```
loop:
  response = send(system, tools, messages)
  append assistant message (text + tool_use bloky)
  if stop_reason != "tool_use": break
  for each tool_use: ověř oprávnění → spusť → tool_result (is_error)
  append user message se všemi tool_result
  if max_turns or Ctrl-C: break
```
- Ctrl-C během streamu → zavřít spojení, ponechat částečnou odpověď, vrátit se do REPL.
- Ctrl-C během nástroje → `kill` process group bash příkazu.

### 3.7 Nástroje (`tools/`)
| Nástroj | Popis | Poznámky |
|---|---|---|
| `bash` | spustí příkaz v `/bin/sh -c` | `fork`+`setpgid`+`exec`, timeout (výchozí 120 s), stdout+stderr sloučené, oříznutí na ~30 kB (začátek+konec) |
| `read_file` | čtení souboru s čísly řádků | `offset`/`limit`, detekce binárek |
| `write_file` | vytvoří/přepíše soubor | vytvoří adresáře |
| `edit_file` | `old_string` → `new_string` | musí být unikátní (nebo `replace_all`), jinak chyba jako v Claude Code |
| `list_dir` | výpis adresáře | `opendir`, skrytí `.git` |
| `grep` | hledání regexem | POSIX `regcomp`, rekurzivně, limit výsledků |
| `glob` | hledání souborů dle vzoru | `fnmatch` + vlastní rekurze (`**`) |

Schémata nástrojů jako statické JSON řetězce v kódu.

### 3.8 Oprávnění (`perm.c`)
- Read-only nástroje (`read`, `ls`, `grep`, `glob`) vždy povoleny.
- `write`, `edit`, `bash` → dotaz `[y]es / [n]o / [a]lways pro tuto session`.
- Režimy: `--mode ask` (výchozí), `--mode auto` (vše povoleno), `/mode`.
- Při zamítnutí se modelu vrátí `tool_result` s `is_error` a důvodem.

### 3.9 REPL a terminál
- Vstup přes vendorovaný **linenoise** (BSD, čisté C, funguje na Tigeru):
  historie, šipky; víceřádkový vstup přes `\` na konci řádku.
- ANSI barvy (Terminal.app na Tigeru je umí), `NO_COLOR` respektovat.
- Žádné TUI/curses — jen streamovaný text, aby to bylo rychlé i na G4.

### 3.10 Slash příkazy
| Příkaz | Funkce |
|---|---|
| `/help` | seznam příkazů |
| `/clear` | smaže historii konverzace |
| `/compact [pokyn]` | nechá model shrnout konverzaci, historii nahradí shrnutím |
| `/goal <cíl>` | nastaví trvalý cíl a agent pracuje autonomně, dokud ho nesplní (viz níže) |
| `/goal` / `/goal clear` | zobrazí / zruší cíl |
| `/model [jméno]` | zobrazí / změní model (i `ollama:<model>`) |
| `/profile [anthropic\|ollama]` | přepne endpoint profil |
| `/models` | seznam modelů (Ollama `/api/tags`) |
| `/mode ask\|auto` | režim oprávnění |
| `/cost` | tokeny (input/output/cache) za session a odhad ceny |
| `/init` | vygeneruje `TINYCODE.md` s popisem projektu |
| `/exit` | konec |

**`/goal` — návrh chování:**
1. Cíl se uloží a vloží do system promptu (`<goal>…</goal>`) a do první zprávy.
2. Modelu se přidá nástroj `goal_status(status: "done"|"blocked", summary)`.
3. Smyčka pokračuje i po `end_turn` — pokud model nezavolal `goal_status`,
   tinycode pošle automatickou zprávu „Pokračuj v práci na cíli; až bude
   splněn a ověřen, zavolej goal_status“.
4. Pojistky: max. počet kol (např. 50), limit tokenů/ceny, Ctrl-C přeruší,
   `blocked` vrátí řízení uživateli s otázkou.
5. Cíl přežije `/compact` (je v system promptu, ne v historii).

### 3.11 Konfigurace a kontext
- `ANTHROPIC_API_KEY` z prostředí, případně `~/.tinycode/config` (key=value):
  ```
  profile=ollama
  ollama.base_url=http://192.168.182.134:11434
  ollama.model=qwen3.6:35b-a3b-coding-nvfp4
  anthropic.model=claude-sonnet-5-5
  ```
- System prompt: krátký popis role + pravidla nástrojů + prostředí
  (cwd, OS, datum) + obsah `TINYCODE.md` z projektu (obdoba CLAUDE.md).
- Přepínače: `-p "prompt"` (neinteraktivní jednorázový běh), `--model`,
  `--mode`, `--max-turns`.

---

## 4. Milníky

| # | Milník | Hotovo když |
|---|---|---|
| M0 | Kostra: Makefile, compat, buf, util | `make` projde s `-Wall -Wextra -std=gnu99 -pedantic` na macOS i Linuxu |
| M1 | net + JSON + plain HTTP + SSE + `llm.c` | `tinycode --profile ollama -p "ahoj"` streamuje odpověď z Ollamy v LAN (bez TLS → nejrychlejší cesta k prototypu, i na G4) |
| M2 | TLS (BearSSL i OpenSSL) | `tinycode --selftest-tls` udělá handshake s `api.anthropic.com` |
| M3 | Anthropic profil | `tinycode --profile anthropic -p "ahoj"` — stejný kód jako M1, jen přes TLS; prompt caching |
| M4 | Nástroje + agentní smyčka | model umí přečíst, upravit soubor a spustit `make` |
| M5 | REPL, oprávnění, Ctrl-C, základní příkazy | interaktivní session, `/clear /model /cost /exit` |
| M6 | `/goal`, `/compact`, `/init`, `TINYCODE.md`, prompt caching | autonomně dotáhne zadaný cíl |
| M7 | **PowerPC port** | běží nativně na iMacu G4 s Tigerem/Leopardem |
| M8 | Úklid: testy, README, release binárky | |

### M7 — PowerPC detailně
1. **Test bez hardwaru napřed:** big-endian build na Linuxu přes
   `qemu-ppc` user-mode (nebo Debian ppc v `qemu-system-ppc`) — chytí
   endianitu a 32bit problémy (`size_t`/`long` = 32 bit!).
2. Na G4: Xcode 2.5 (10.4) nebo 3.1.4 (10.5) → `gcc-4.0`/`gcc-4.2`.
3. `make TLS=bearssl` — BearSSL se přeloží jako součást buildu (žádné `.a` předem).
4. Ověřit: `/dev/urandom`, `getaddrinfo` (na 10.4 je), `poll` (na 10.4 má
   chyby s TTY → pro sockety OK, pro stdin použít `select`), `regcomp`, `fnmatch`.
5. Výkon: handshake ECDHE P-256 v BearSSL na G4 cca desítky ms; AES-GCM bez
   HW akcelerace, ale objem dat je malý → OK. Keep-alive spojení.
6. Univerzální binárka (volitelně): `-arch ppc -arch i386` na 10.5.

---

## 5. Rizika

| Riziko | Opatření |
|---|---|
| API jednou vypne TLS 1.2 | BearSSL umí jen 1.2 → připravená výměna backendu za mbedTLS 3.x (TLS 1.3, C99) díky abstrakci `tls.h`; fallback `TINYCODE_PROXY` |
| Špatné hodiny na G4 | jasná chybová hláška, nastavení přes NTP / ručně |
| Expirace CA bundle | `certs/cacert.pem` jako soubor vedle binárky, snadno aktualizovatelný |
| Lokální modely spolehlivě nevolají nástroje | volit modely s tool callingem (ověřeno: qwen3.6 coding volá nástroje správně), kratší system prompt pro lokální modely |
| Ollama server nedostupný (stroj spí/vypnutý) | jasná chyba + timeout na connect, `/profile anthropic` přepne na cloud |
| Nevalidní UTF-8 z nástrojů | sanitizace před odesláním |
| Dlouhé konverzace / RAM (G4: 256 MB–1 GB) | `/compact`, oříznutí výstupů nástrojů, arena alokace |
| 32bit platforma | žádné předpoklady o velikosti typů, `size_t` všude, testy pod qemu-ppc |

---

## 6. Odhad rozsahu
~5–7 tisíc řádků vlastního C (bez BearSSL a linenoise). Binárka
s BearSSL ~300–400 kB.

---

## 7. Stav implementace (30. 11. 2026)

| Milník | Stav |
|---|---|
| M0 kostra, compat, buf | hotovo |
| M1 net + JSON + HTTP + SSE + `llm.c` | hotovo, ověřeno proti Ollamě na 192.168.182.134 |
| M2 TLS (BearSSL, OpenSSL, none) | hotovo, `--selftest-tls` proti api.anthropic.com projde s BearSSL i OpenSSL |
| M3 Anthropic profil + prompt caching | hotovo, ověřeno reálnými requesty (tool use, cache read/write) |
| M4 nástroje + agentní smyčka | hotovo |
| M5 REPL, oprávnění, Ctrl-C, příkazy | hotovo (ověřeno i v pseudo-TTY) |
| M6 `/goal`, `/compact`, `/init`, `TINYCODE.md`, auto-compact | hotovo, `/goal` ověřen i s reálným modelem |
| M7 PowerPC port | kód připravený (select místo poll, žádné funkce chybějící v 10.4, čistý 32bit překlad); test na skutečném G4 provede uživatel: `make CC=gcc && make test && make test-live` |
| M8 testy, README | hotovo: `make test` (217 unit kontrol + 64 e2e), `make test-live` (6/6), čisté pod ASan/UBSan |

Odchylky od plánu:
- JSON používá malloc strom místo arény (jednodušší, uvolnění přes `json_free`).
- `TINYCODE_PROXY` není samostatná proměnná: TLS proxy se nastaví přes `anthropic.base_url = http://proxy:port`.
- Ruční nastavení času pro BearSSL (`--insecure-time`) se nedělalo; při špatných hodinách se vypíše jasná chyba.
