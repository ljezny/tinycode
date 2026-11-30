# tinycode

Malý agent pro programování ve stylu Claude Code, napsaný v čistém C (C99, POSIX).
Jedna binárka asi 300 kB, žádné závislosti mimo libc. Cílem je, aby běžela
i na PowerPC iMacu G4 s Mac OS X 10.4/10.5.

- **Modely:** Anthropic API (`api.anthropic.com`, HTTPS) a **Ollama** (≥ 0.14) přes
  stejné Messages API (`/v1/messages`). Ollama v LAN jede přes čisté HTTP,
  takže na starém stroji nepotřebuje TLS.
- **Nástroje:** `bash`, `read_file`, `write_file`, `edit_file`, `list_dir`, `grep`, `glob`.
- **Příkazy:** `/plan`, `/goal`, skilly (`/skills`, `/<skill>`), `/compact`, `/model`, `/profile`, `/models`, `/mode`,
  `/cost`, `/init`, `/clear`, `/help`, `/exit`.
- **TLS:** vendorovaný BearSSL (výchozí, TLS 1.2), volitelně OpenSSL, nebo bez TLS.

## Sestavení

```sh
make                      # BearSSL (vendor/bearssl), výsledek ./tinycode
make TLS=openssl OPENSSL_PREFIX=/opt/homebrew/opt/openssl@3 BIN=tinycode-openssl
make TLS=none             # jen http:// (např. Ollama v LAN)
make install PREFIX=/usr/local   # binárka + share/tinycode/cacert.pem
```

### Mac OS X 10.4 / 10.5 na PowerPC (iMac G4)

1. Nainstaluj Xcode 2.5 (10.4) nebo 3.1.4 (10.5), tedy GCC 4.0/4.2 a GNU make.
2. Zkopíruj adresář projektu a spusť `make CC=gcc`. BearSSL se přeloží
   automaticky, nic dalšího není potřeba.
3. `certs/cacert.pem` musí ležet vedle binárky (`./certs/` nebo `../certs/`),
   v `~/.tinycode/cacert.pem`, nebo na něj musí ukazovat `TINYCODE_CA_FILE`.
   Systém 10.4 žádný PEM balík nemá. Po instalaci přes `make install` se
   použije `PREFIX/share/tinycode/cacert.pem`.
4. **Zkontroluj datum a čas.** Bez správných hodin se nedá ověřit certifikát
   (častý problém s vybitou PRAM baterií). Chyba pak zní
   „certificate expired or not yet valid - check the system clock“.
5. Volitelně univerzální binárka na 10.5: `make CFLAGS="-O2 -arch ppc -arch i386"`.

Nejjednodušší provoz na G4 je proti Ollamě v síti. Ta běží přes HTTP,
takže se vůbec nepoužije TLS a šetří se CPU.

## Použití

```sh
tinycode                                  # interaktivní session
tinycode -p "oprav failing testy"         # jeden prompt a konec
echo "vysvětli main.c" | tinycode -p -    # prompt ze stdin
tinycode --profile ollama --model qwen3-coder
tinycode --model ollama:qwen3.6:35b-a3b-coding-nvfp4   # přepne i profil
tinycode --mode auto                      # nástroje bez ptaní
tinycode --selftest-tls                   # test HTTPS spojení na api.anthropic.com
```

V REPL řádek končící `\` pokračuje na dalším řádku. Ctrl-C přeruší běžící
odpověď nebo příkaz, dvojité Ctrl-C ukončí program a Ctrl-D (nebo `/exit`) session.

### Příkazy

| Příkaz | Funkce |
|---|---|
| `/plan <úkol>` | strukturovaný plán: model (jen s nástroji pro čtení) zavolá `create_plan` s kroky rozdělenými do fází šablony, tinycode plán zkontroluje, uloží (`plans/<název>.json` + `.md`) a po schválení (`y`) ho model provádí krok po kroku |
| `/plan resume [název]` | načte uložený plán (výchozí: poslední) a pokračuje v něm |
| `/plan template` | ukáže šablonu plánu; když žádná vlastní není, vytvoří `~/.tinycode/plan-template.md` k úpravě |
| `/plan`, `/plan off` | přepne / vypne plánovací režim (prompt `plan>`) |
| `/todo` | checklist s detaily; `/todo done\|undo\|skip\|start <n> [poznámka]`, `/todo add <název> [\| hotovo když]`, `/todo clear` |
| `/skills` | seznam skillů; `/<jméno> [argumenty]` skill spustí |
| `/goal <text>` | autonomní práce: agent pokračuje, dokud nezavolá `goal_status` (`done`/`blocked`) nebo nedojde limit `goal_max_turns` |
| `/goal`, `/goal clear` | zobrazí / zruší cíl |
| `/compact [pokyny]` | shrne konverzaci a nahradí jí historii (spouští se i automaticky při 80 % `context_limit`) |
| `/image <cesta> [text]` | přiloží obrázek k další zprávě (s textem se rovnou odešle) |
| `/paste [text]` | přiloží obrázek ze schránky (macOS `osascript`, Linux `wl-paste`/`xclip`) |
| `/model` | výběr ze všech modelů na všech serverech (Ollama `/api/tags`, Anthropic `/v1/models`) a přepnutí číslem; model, který má vlastní profil (např. `qwen27`), přepne na ten profil |
| `/model <jméno\|číslo>` | nastaví model přímo; `profil:<model>` přepne i profil |
| `/profile [jméno]` | seznam nebo přepnutí endpoint profilu |
| `/models` | modely na serveru (Ollama `/api/tags`, Anthropic `/v1/models`) |
| `/mode ask\|auto` | ptát se na `write_file`/`edit_file`/`bash`, nebo ne |
| `/context` | velikost kontextu (odkud se vzala), zaplnění a odhad rozpadu: system prompt, nástroje, historie, obrázky |
| `/cost` | tokeny a odhad ceny |
| `/init` | nechá agenta vytvořit `TINYCODE.md` s popisem projektu |
| `/clear`, `/help`, `/exit` | |

Při dotazu na povolení: `y` = jednou, `a` = vždy pro tento nástroj, `n` = zamítnout.
V neinteraktivním režimu (`-p`) se v režimu `ask` zápisy a `bash` zamítají.

## Konfigurace

`~/.tinycode/config` (nebo `--config FILE`, `TINYCODE_CONFIG`), formát `klíč = hodnota`:

```ini
profile = ollama                 # výchozí profil
mode = ask                       # ask | auto
max_turns = 50                   # kol s nástroji na jednu zprávu
goal_max_turns = 30              # pokračovacích kol pro /goal
show_thinking = 1
timeout = 300                    # síťový timeout v sekundách
# ca_file = /cesta/k/cacert.pem

ollama.base_url = http://192.168.182.134:11434
ollama.model = qwen3.6:35b-a3b-coding-nvfp4
ollama.context_limit = 32768

anthropic.model = claude-sonnet-5-5
# anthropic.api_key = ...        # nebo proměnná ANTHROPIC_API_KEY

# libovolný další profil kompatibilní s Messages API:
# lan.base_url = http://10.0.0.5:8080
# lan.model = muj-model
```

Globálně ještě `compact_at = 80`, `plans_dir = plans`, `plan_remind = 6`.

Klíče profilu: `base_url`, `api_key`, `model`, `max_tokens`, `cache_control`, `detect_context`
(prompt caching), `require_key`, `context_limit`, `price_in`, `price_out` (USD za 1M tokenů).

Proměnné prostředí: `ANTHROPIC_API_KEY`, `OLLAMA_HOST`, `TINYCODE_PROFILE`,
`TINYCODE_CA_FILE` / `SSL_CERT_FILE`, `NO_COLOR`.

Bez nastaveného profilu se použije `anthropic`, pokud existuje API klíč, jinak `ollama`.

**Skilly:** složky `~/.tinycode/skills/<jméno>/SKILL.md` (globální) a
`.tinycode/skills/<jméno>/SKILL.md` (projekt, má přednost). Soubor začíná hlavičkou:

```markdown
---
name: release
description: Postup vydání nové verze (kdy ho použít)
---
1. spusť `make test`
2. ...
```

Do system promptu jde jen seznam jmen a popisů. Model si celý skill načte nástrojem
`skill`, když se hodí, nebo ho spustíš sám `/release v1.2`. Pomocné soubory můžou ležet
ve stejné složce.

**Obrázky (vision):** napiš do zprávy `@cesta/obrazek.png`, přetáhni soubor do terminálu
(cesta s `\ ` nebo v uvozovkách se pozná), použij `/image` nebo `/paste`. Model si umí obrázek
přečíst i sám přes `read_file` (screenshoty, diagramy v projektu). Podporované jsou PNG, JPEG, GIF
a WebP. Obrázky nad 3,7 MB se na macOS zmenší přes `sips`. Funguje s Anthropicem i s Ollama
modely, které mají schopnost `vision` (oba qwen modely na serveru ji mají).

**Kontext a auto-compact:** po každé odpovědi REPL ukáže zaplnění, např.
`[##........] context 26k / 131k (20%) - auto-compact at 80%`. U Ollamy se skutečná délka
kontextu zjistí ze serveru (`/api/ps`, jinak `num_ctx` z `/api/show`), pokud ji v configu
nenastavíš ručně (`ollama.context_limit`). Při dosažení `compact_at` (výchozí 80 %) se
konverzace sama shrne, a to i uprostřed dlouhé práce s nástroji (pak model pokračuje).

**Limit délky odpovědi (`max_tokens`):** výchozí je 32768 pro Ollamu a 32000 pro Anthropic
(`<profil>.max_tokens` v configu). Když odpověď limit přesto vyčerpá, tinycode to nepřejde:
bez volání nástroje pošle model pokračovat menšími kroky. Uříznuté volání nástroje
(nekompletní JSON) nespustí a vrátí chybu s radou, ať velký soubor píše po částech
(`write_file` s `append: true`). Model má v instrukcích psát kód rovnou do souborů,
ne do přemýšlení.

**Zacyklení:** když model začne generovat stále stejný text (typicky smyčka v přemýšlení),
tinycode stream přeruší a pošle mu pokyn, ať přestane přemýšlet a jedná. Po třech
pokusech to vzdá. V plánovacím režimu se odpověď „ano/ok/yes“ v chatu převede na pokyn
zavolat `exit_plan_mode`.

**Plány krok po kroku:** stav plánu drží tinycode, ne model.
- *Fáze ze šablony* (výchozí: kontrola prostředí → analýza současného stavu → návrh řešení →
  implementace → sestavení → testy → dokumentace). Každý krok má `phase`, `title`, `detail`
  a `done_when`. Plán bez povinné fáze, se špatným pořadím nebo bez `done_when` tinycode
  odmítne a modelu řekne, co opravit. Fáze s `?` (např. `docs?`) je volitelná.
- *Provádění:* model vidí v každém požadavku jen aktuální krok s detailem a podmínkou;
  stav mění nástroji `update_step` (`done` vyžaduje důkaz v `note`), `add_step`, `edit_step`.
  Rozpracovaný smí být jen jeden krok.
- *Připomínky:* po `plan_remind` (výchozí 6) akcích bez aktualizace plánu dostane model
  připomínku aktuálního kroku; když skončí s otevřenými kroky, tinycode ho popostrčí dál
  (max `goal_max_turns` kol). Zablokovaný krok (`blocked`) běh zastaví.
- *Zobrazení:* checklist seskupený podle fází po každé změně, `/todo`, a ve stavovém řádku
  `plan 3/9: <krok>`. Plán se ukládá po každé změně (`.json` je zdroj pravdy, `.md` pro čtení)
  a přežije `/compact` i restart.
- *Šablona:* `.tinycode/plan-template.md` (projekt) nebo `~/.tinycode/plan-template.md`.
  Sekce `## Phases` s řádky `- klíč: Název - popis` určuje vynucované fáze; šablona bez této
  sekce znamená volný plán.

**Instrukce pro projekt:** `TINYCODE.md` v aktuálním adresáři a `~/.tinycode/TINYCODE.md`
se přidávají do system promptu (obdoba `CLAUDE.md`).

**Když TLS nejde (TLS=none build):** nasměruj `anthropic.base_url` na
`http://` TLS proxy na jiném stroji, např. `stunnel` v klientském režimu
(`accept = 0.0.0.0:8443`, `connect = api.anthropic.com:443`) a
`anthropic.base_url = http://proxy:8443`.

## Testy

```sh
make test        # 357 unit kontrol (C) + 152 end-to-end testů proti mock serveru (offline)
make test-live   # TLS na api.anthropic.com + reálný agent proti Ollamě (OLLAMA_URL, OLLAMA_MODEL)
```

Mock server (`tests/mock_server.c`) je napsaný v C a skripty v POSIX `sh`,
takže testy jdou spustit i na samotném G4.

## Architektura

```
main.c        REPL (linenoise), -p režim, signály
commands.c    slash příkazy, /plan, spouštění skillů
skills.c      načítání SKILL.md, nástroj skill
taskplan.c    strukturované plány: fáze, kroky, kontrola, JSON/MD, checklist
agent.c       historie zpráv, agentní smyčka, /goal, /compact, system prompt
tools/        bash, read/write/edit, list_dir, grep, glob
perm.c        povolování akcí
llm.c         Messages API: stavba requestu, SSE stream → content bloky, retry
sse.c         SSE parser            http.c  HTTP/1.1 klient, chunked, keep-alive
net.c         TCP se select()       tls.h   tls_bearssl.c / tls_openssl.c / tls_none.c
json.c buf.c  JSON a buffery        compat.c  přenositelnost (Tiger)
```

Licence vendorovaných knihoven: BearSSL (MIT, `vendor/bearssl/LICENSE.txt`),
linenoise (BSD-2, `vendor/linenoise/LICENSE`). CA balík z curl.se (Mozilla, MPL 2.0).
