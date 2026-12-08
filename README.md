# tinycode

Malý agent pro programování ve stylu Claude Code, napsaný v čistém C (C99, POSIX).
Jedna binárka asi 300 kB, žádné závislosti mimo libc. Cílem je, aby běžela
i na PowerPC iMacu G4 s Mac OS X 10.4/10.5.

- **Modely:** Anthropic API (`api.anthropic.com`, HTTPS) a **Ollama** (≥ 0.14) přes
  stejné Messages API (`/v1/messages`). Ollama v LAN jede přes čisté HTTP,
  takže na starém stroji nepotřebuje TLS.
- **Nástroje:** `bash`, `read_file`, `write_file`, `edit_file`, `remember`, `list_dir`, `grep`, `glob`,
  `repo_map`, `web_search`, `github_search_code`, `github_search_repos`, `github_read`, `web_fetch`,
  `download`.
- **Příkazy:** `/plan`, `/goal`, skilly (`/skills`, `/<skill>`), `/compact`, `/model`, `/profile`, `/models`, `/mode`,
  `/cost`, `/context`, `/trust`, `/init`, `/clear`, `/help`, `/exit`.
- **TLS:** vendorovaný BearSSL (výchozí, TLS 1.2), volitelně OpenSSL, nebo bez TLS.

## Instalace

```sh
curl -fsSL https://raw.githubusercontent.com/ljezny/tinycode/main/install.sh | sh
```

Instalátor stáhne zdrojáky z větve `main`, přeloží je (potřebuje `cc` a `make`;
na macOS `xcode-select --install`) a nainstaluje `tinycode` do `/usr/local/bin`,
pokud do něj smí zapisovat, jinak do `~/.local/bin`. CA bundle dá do
`../share/tinycode/`. Proměnné: `TINYCODE_BIN_DIR` (kam), `TINYCODE_REF`
(větev, tag nebo commit), `TINYCODE_TLS` (`bearssl`, `openssl`, `none`).

Při první instalaci (když ještě není `~/.tinycode/config`) se rovnou spustí
**`tinycode --setup`**. Ten najde Ollamu na tomhle počítači a zeptá se na další
servery v síti. U každého nabídne modely a ty si vybereš. U lokální Ollamy, která
model načte jen s malým kontextem (často 4096 tokenů), umí vytvořit variantu
`<model>-32k`. Zeptá se taky na Claude API klíč a ověří ho. Config uloží
s právy 600 a starý přejmenuje na `config.bak`. `--setup` jde kdykoli spustit znovu.

**Aktualizace:** při startu interaktivní session se tinycode nejvýš jednou za den
(timeout 3 s, výsledek v `~/.tinycode/update-check`) zeptá GitHubu, jestli má
`main` commity, které tahle binárka nemá. Když ano, vypíše
`update available: N new commits on main - run tinycode --update`. Sám nic neinstaluje.
`tinycode --update` u binárky v git checkoutu udělá `git pull --ff-only && make`,
jinak znovu spustí instalátor do stejného adresáře. Kontrolu vypne
`update_check = 0` v configu nebo `TINYCODE_NO_UPDATE_CHECK=1`. Commit buildu
ukáže `tinycode --version`.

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
tinycode --github                         # pracuje na issues repozitáře na GitHubu (viz níže)
tinycode --selftest-tls                   # test HTTPS spojení na api.anthropic.com
```

V REPL řádek končící `\` pokračuje na dalším řádku. Ctrl-C přeruší běžící
odpověď nebo příkaz, dvojité Ctrl-C ukončí program a Ctrl-D (nebo `/exit`) session.

### Příkazy

| Příkaz | Funkce |
|---|---|
| `/plan <úkol>` | strukturovaný plán: tinycode se modelu ptá po jedné otázce (druh práce, požadavky, iterace, kroky fází), každou odpověď zkontroluje, plán složí sám, uloží (`plans/<název>.json` + `.md`) a po schválení (`y`) ho model provádí krok po kroku |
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
| `/context` | velikost kontextu (odkud se vzala), zaplnění a odhad rozpadu: system prompt, nástroje, historie, obrázky; rychlost (prefill, tok/s) a stav cache |
| `/cost` | tokeny, odhad ceny a rychlost |
| `/trust [on\|off\|always\|forget]` | volná ruka uvnitř aktuální složky (viz Pracovní složka) |
| `/init` | nechá agenta vytvořit `TINYCODE.md` s popisem projektu |
| `/clear`, `/help`, `/exit` | |

Při dotazu na povolení: `y` = jednou, `a` = vždy pro tento nástroj, `n` = zamítnout.
V neinteraktivním režimu (`-p`) se v režimu `ask` zápisy a `bash` zamítají.

## Konfigurace

`~/.tinycode/config` (nebo `--config FILE`, `TINYCODE_CONFIG`), formát `klíč = hodnota`:

```ini
profile = ollama                 # výchozí profil
mode = ask                       # ask | auto
max_turns = 50                   # kol s nástroji BEZ pokroku (změna souboru, úspěšný příkaz, krok plánu); strop 10×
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

Globálně ještě `compact_at = 80`, `plans_dir = plans`, `step_budget = 25`, `plan_ask = 0`,
`plan_look = 1` (model se dívá na obrázek ze selftestu; `0` pro modely bez vidění),
`phase_tools = 1`, `step_context = auto`, `repo_map = 1` (viz níže).

Klíče profilu: `base_url`, `api_key`, `model`, `max_tokens`, `cache_control`, `detect_context`
(prompt caching), `require_key`, `context_limit`, `think`, `price_in`, `price_out` (USD za 1M tokenů).

### Pomoc menším modelům (rychlost a spolehlivost)

- **Stabilní začátek promptu:** systémový prompt se mezi kroky nemění. Stav plánu
  (aktuální krok, deník) je v konverzaci jednou, jako blok `<plan_status>`, a zůstává
  tam, kam byl vložen, dokud se stav nezmění (nový krok, ověřený požadavek, kompakce).
  Dřív se s každým požadavkem stěhoval na konec poslední zprávy a server ho pokaždé
  počítal znovu. Ollama tak znovu použije celý už spočítaný začátek konverzace
  (KV cache) a u Anthropicu funguje prompt caching.
- **`<profil>.think = auto`** (jen Ollama): model přemýšlí jen tam, kde se to vyplatí.
  Přemýšlení je zapnuté na začátku tahu, na novém kroku plánu, v plánovacím režimu,
  v kontrolním bodě, ve fázích s dokumentem, review nebo ověřováním a po chybě
  nástroje. U běžných kol s nástroji je vypnuté. Po zacyklení nebo useknutí odpovědi
  je vypnuté vždy, stejně jako při kompakci. Řádek `[request …]` přepnutí hlásí jako
  `thinking switched`, takže je vidět, jestli po něm cache vydržela.
  Další hodnoty: `on`, `off` a `model` (výchozí: pole `thinking` se neposílá).
- **`<profil>.effort = low`:** jak moc má model přemýšlet, když přemýšlí. Posílá se jako
  `output_config.effort`. U Ollamy je to jediná páka na délku přemýšlení (`budget_tokens`
  přijme, ale nedodržuje) a platné názvy určuje model: vypíše je
  `curl <server>/api/show -d '{"model":"<model>"}'` v poli `thinking.values`
  (například `low`, `medium`, `xhigh`). Bez nastavení platí výchozí úroveň modelu.
- **`phase_tools = hide | filter | off`:** skupiny nástrojů podle fáze plánu ze šablony,
  `(tools: read, write, bash, web)`. `hide`: model dostane jen nástroje svého kroku;
  je to výchozí, když se kontext mezi kroky čistí (pak se prompt počítá znovu tak jako tak).
  `filter`: seznam nástrojů je stále stejný a volání mimo fázi tinycode odmítne; výchozí
  při `step_context = keep`, kde změna seznamu stojí cache. `off`: bez omezení.
- **Dohodnuté příkazy a nástroj `run`:** kontrola prostředí končí otázkou, kterými příkazy
  se projekt sestavuje, testuje a spouští (`build`, `test`, `run`). Uloží se do plánu
  a další kroky je pouštějí jménem, `run(name="build")`. Kroky Implement, Build a Code
  review proto nemají `bash`. Krok Implement má build jako svou kontrolu: neuzavře se,
  dokud build neprojde, a samostatný krok Build pak proběhne bez volání modelu. Když se
  žádné příkazy nedohodnou, kroky si `bash` nechají.
- **Cache u každého požadavku:** po každé odpovědi modelu (i uprostřed kroku plánu)
  tinycode vypíše řádek `[request 31k tok: same prefix 96%, ~1.3k new - prefill 4.1s,
  38 tok/s]`: kolik požadavku je stejné jako minule (to může server vzít z cache), kolik
  je nového a jak dlouho prefill opravdu trval. `nothing to reuse (…)` znamená, že se
  změnil začátek promptu (systémový prompt, nástroje, nová konverzace kroku);
  `CACHE LOST` znamená, že prompt zůstal stejný, ale server ho stejně počítal celý.
- **Statistiky rychlosti:** stavový řádek po každé odpovědi ukazuje prefill (dobu do
  prvního tokenu), shodný začátek požadavku s předchozím a tok/s. `/context` navíc
  vypíše průměrný a nejdelší prefill, změřenou rychlost prefillu a od které zprávy se
  požadavek liší. Počítá i **prefilly celé konverzace** (změnil se systémový prompt
  nebo nástroje) a **ztrátu cache na serveru**. Ta nastane, když začátek požadavku
  zůstal stejný, ale prefill trval tak dlouho, jako by Ollama počítala celý kontext
  znovu (model se uvolnil z paměti po `OLLAMA_KEEP_ALIVE`, jiný klient, nebo model
  cache neumí znovu použít).
- **`step_context = auto | fresh | keep`:** každý krok plánu běží jako samostatná
  konverzace: tinycode ji před krokem smaže a začne znovu se zadáním a stavem plánu
  (zprávy z předchozích kroků, deník, aktuální krok). `keep` konverzaci nechává
  a další krok do ní jen připíše; `auto` a `fresh` se chovají stejně.
- **`plan_budget = 3`:** kolik nahlédnutí do souborů smí model použít při přípravě plánu.
  Platí jen pro otázku na příkazy pro build a testy; ostatní otázky nástroje nemají.
  `0` nahlížení vypne.
- **`step_budget = 25`:** kolik volání nástrojů smí krok plánu použít, než se tinycode
  zeptá uživatele (`0` = bez limitu). U kroků s příkazem je to počet volání, která
  nepohnula výsledkem příkazu.
- **`bash` na pozadí:** program, který běží trvale (server, GUI aplikace, watcher), spustí
  model s `"background": true`. Volání se hned vrátí s PID a souborem s výstupem
  (`.tinycode/out/bg-*.log`); program běží dál i po skončení tinycode, zastaví se `kill <pid>`.
- **Zkrácený výstup příkazů:** dlouhý výstup `bash` se zkrátí na začátek, konec
  a řádky s `error`/`warning`/`fail`… i s okolím. Celý výstup se uloží do
  `.tinycode/out/<n>.log` a model dostane jeho cestu. Limit je asi 15 % kontextu
  (6–30 KB).
- **Mapa projektu (`repo_map = 1`):** do systémového promptu se jednou za sezení přidá
  seznam zdrojových souborů a jejich hlavních definic (asi 4 % kontextu, nejvýš 8 KB).
  Vynechává `vendor`, `build`, skryté adresáře a `.gitignore`. Nástroj `repo_map`
  vrátí podrobnou mapu s čísly řádků, volitelně jen pro podadresář.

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

**PDF:** `read_file` i `web_fetch` umí PDF – vrátí vytažený text (bez OCR, takže naskenované stránky
text nemají a dostanou poznámku) s hlavičkou `--- page N ---` před každou stránkou a s čísly
řádků jako u textu, takže funguje i `offset`/`limit`. Parametrem `pages` se vybírají stránky
(`"3"`, `"2-5"`, `"4-"`). Parser je vlastní v čistém C (`pdf.c`, `inflate.c`, bez zlib):
objektové streamy, FlateDecode/LZW/ASCII85/ASCIIHex, ToUnicode CMapy, WinAnsi/MacRoman
a `/Differences` včetně českých znaků. Šifrovaná PDF hlásí chybu.

**Kontext a auto-compact:** po každé odpovědi REPL ukáže zaplnění, např.
`[##........] context 26k / 131k (20%) - auto-compact at 80%`. U Ollamy se skutečná délka
kontextu zjistí ze serveru (`/api/ps`, jinak `num_ctx` z `/api/show`), pokud ji v configu
nenastavíš ručně (`ollama.context_limit`). Při dosažení `compact_at` (výchozí 80 %) se
konverzace sama shrne, a to i uprostřed dlouhé práce s nástroji (pak model pokračuje).

**Úklid historie místo kompakce:** z konverzace se zahazuje, co už neplatí nebo je na disku:
přečtení souboru, který se potom změnil nebo byl přečten znovu (i jako součást většího
rozsahu), obsah zapsaných souborů, texty dokončených úprav a starší výstup příkazu, který
běžel znovu. Dělá se to po dávkách, až když je kontext z větší části plný (od 3/4 prahu
`compact_at` a pak vždy po dalších 10 % kontextu), protože každý zásah do starších zpráv
stojí server jeden prefill od toho místa. Na prahu kompakce se uklidí znovu, a když to
stačí, konverzace se neshrnuje vůbec.

**Krátké shrnutí:** shrnutí se píše rychlostí výstupu modelu a pak se znovu čte jako nový
kontext, takže jeho délka se platí dvakrát. V kroku plánu se proto model ptá jen na to, co
tinycode sám nenese (co zjistil, co se rozhodl udělat, co je hotové, další akce; nejvýš
250 slov), mimo plán nejvýš 400 slov. Při `think = auto`/`off` se nepřemýšlí a výstup je
omezený (`max_tokens` 1000 / 1600).

**Po kompakci se vrátí rozpracovaná místa:** shrnutí neobsahuje text souborů, takže
tinycode k němu přiloží místa, na kterých model naposledy pracoval (poslední úpravy
a čtení, nejvýš 5 míst a asi 10 % kontextu), tak jak jsou teď na disku. Model je nemusí
číst znovu.

**Čtení po malých kusech:** dlouhý zdrojový soubor se vrací jen jako osnova: jeden
řádek na definici s rozsahem řádků a jejím prvním řádkem (`593-972  struct SelfTestView: View {
<- 380 lines: read it in parts`), žádný kód, takže model vidí, co je velké, dřív než si o to řekne. Jedno čtení dlouhého
souboru vrátí nejvýš tolik řádků, kolik smí mít soubor vrácený celý (kontext / 384, 120 až
600) - platí pro rozsah i pro definici podle jména; zbytek se čte dalším voláním, jen
když je potřeba. Od poloviny zaplněného kontextu dostane model s výsledkem čtení
připomínku, kolik zbývá do kompakce (jednou na odpověď).

**Osnova i pro dokumenty:** dlouhý Markdown (víc řádků, než smí mít soubor vrácený celý,
nebo přes ~60 znaků na takový řádek) se vrací jako seznam nadpisů s řádky jejich sekcí.
Sekci si model přečte podle nadpisu (`symbol="Self-test"`, víc sekcí oddělených `;`,
stačí i část nadpisu). Dokumenty plánu mají sekce vynucené, takže to funguje i na těch,
které už existují.

**Neúspěšná úprava se nejdřív zopakuje:** když `edit_file`/`write_file` selže právě ve
chvíli, kdy kontext dosáhl prahu kompakce, kompakce se o jeden požadavek odloží (do 92 %
kontextu). Text úpravy je totiž jen v konverzaci a shrnutí by ho zahodilo.

**Code review z git diffu:** v gitu si tinycode na začátku každého kroku zapamatuje stav
pracovního stromu (commit, nebo `git stash create`, když jsou v něm necommitnuté změny; nic
se tím nemění). Krok Code review pak dostane rovnou diff souborů změněných v iteraci od
jejího začátku - i toho, co kroky mezitím commitly, a nových souborů, které git ještě
nesleduje (nejvýš asi 6k tokenů). Soubory se nečtou celé; okolí změny si model přečte jako
definici podle jména. Mimo git se změněné soubory čtou celé jako dřív.

**Výsledky nástrojů podle kontextu:** velikost toho, co nástroje vracejí, se řídí
`context_limit`. Jeden výsledek zabere nejvýš asi 10 % kontextu, `read_file` bez `limit` vrátí
při 32k kontextu 256 řádků (při 200k 1562, nejvýš 2000) a na konci řekne, kolik řádků zbývá,
`grep` vrátí 50 shod (nejvýš 200), `glob` 99 cest (nejvýš 500).

**Osnova místo celého souboru:** delší zdrojový soubor (při 32k kontextu nad 120 řádků, při
64k nad 170, nejvýš 600) vrátí `read_file` bez `offset`/`limit` jako osnovu: prvních 40 řádků
a jména definic, s hotovým příkladem volání. Funkce, třídy nebo typy pak model čte jménem,
i několik najednou: `read_file(path, symbol="load,play")`. Samotný `offset` bez `limit`
vrátí u takového souboru jen 80 řádků, ne zbytek souboru. V kroku Code review se
soubory čtou celé.

**Úklid historie:** před každým požadavkem tinycode z konverzace vyhodí, co je na disku nebo
níž v konverzaci: obsah už zapsaného `write_file`, výpis souboru, který se od čtení změnil nebo
byl přečten znovu, a výstup příkazu, který běžel znovu. Na místě zůstane krátká poznámka
`[tinycode: …]`. Model tak pracuje s nejnovějším stavem a kontext se plní pomaleji.

**Limit délky odpovědi (`max_tokens`):** výchozí je 32768 pro Ollamu a 32000 pro Anthropic
(`<profil>.max_tokens` v configu). Když odpověď limit přesto vyčerpá, tinycode to nepřejde:
bez volání nástroje pošle model pokračovat menšími kroky. Uříznuté volání nástroje
(nekompletní JSON) nespustí a vrátí chybu s radou, ať velký soubor píše po částech
(`write_file` s `append: true`). Model má v instrukcích psát kód rovnou do souborů,
ne do přemýšlení.

**Zacyklení:** když model začne generovat stále stejný text (typicky smyčka v přemýšlení),
tinycode stream přeruší a pošle mu pokyn, ať přestane přemýšlet a jedná. Po třech
pokusech to vzdá. V plánovacím režimu odpověď „ano/ok/yes“ v chatu spustí naposledy
uložený plán; jiná zpráva se bere jako připomínka a plán se sestaví znovu.

**GitHub a web:** model umí hledat kód ve veřejných repozitářích (`github_search_code`,
GitHub code search), hledat repozitáře (`github_search_repos`), číst soubory a adresáře
(`github_read`) a stahovat stránky jako text (`web_fetch`, s přesměrováním a stránkováním).
`web_search` hledá na webu přes DuckDuckGo bez klíče. Posílá POST formulář, při captche
zkusí verzi lite, mezi dotazy drží pauzu 1,5 s a vrací název, URL a úryvek.
Otázky ze sítě Stack Exchange (Stack Overflow, Super User, Ask Ubuntu, `*.stackexchange.com`)
čte `web_fetch` přes veřejné Stack Exchange API: samotné stránky pouštějí jen prohlížeč
(výzva Cloudflare, HTTP 403). Vrátí otázku a nejlépe hodnocené odpovědi jako text. U jiných
webů s touto ochranou `web_fetch` modelu řekne, že adresu nemá zkoušet znovu.
S profilem na `api.anthropic.com` hledá místo toho **Anthropic web search** (serverový
nástroj: hledání provede přímo API a výsledky i s citacemi přijdou v odpovědi; platí se
za dotazy podle ceníku Anthropic). Řídí to `<profil>.web_search = auto | local | anthropic`
(`auto` je výchozí, `local` = vždy DuckDuckGo) a verzi nástroje
`<profil>.web_search_type` (výchozí `web_search_20260209`, pro starší modely
`web_search_20250305`).
Jsou jen pro čtení, takže nepotřebují schválení a fungují i v plánovacím režimu. Hledání kódu
potřebuje GitHub token: vezme se z `GITHUB_TOKEN`/`GH_TOKEN`, z `github_token` v configu,
nebo automaticky z `gh auth token`. Token se posílá jen na `api.github.com`. Dotazy a URL
odcházejí na externí služby; vypnout jde přes `web_tools = off`. Pro ladění:
`tinycode --run-tool github_search_repos '{"query":"readline"}'`.

**Typy plánů:** `/plan bug …`, `/plan research …`, `/plan refactor …`, `/plan feature …`,
`/plan task …`,
nebo jen `/plan …` a tinycode se na druh práce modelu zeptá jako na první otázku.
`/plan types` vypíše typy, `/plan template <typ>` vytvoří upravitelnou kopii v
`~/.tinycode/plan-templates/<typ>.md` (projekt: `.tinycode/plan-templates/`). Vlastní typ =
nový soubor v té složce.

| Typ | Průběh | Tvrdé kontroly |
|---|---|---|
| **feature** | požadavky → prostředí → analýza → návrh → iterace (implementace, build, test + **selftest**, review) → ověření | viz níže (SDLC); produkt se testuje jako celek svým selftestem |
| **bugfix** | prostředí → **reprodukce** → **příčina + všechny výskyty** → oprava → ověření → regresní test → review | reprodukční příkaz musí **selhat**; po opravě musí **ten samý** příkaz projít + testy; dokumenty `bug.md`, `rootcause.md` (Root cause, All occurrences, Fix strategy); review přečte všechny změněné soubory |
| **research** | rozsah → zdroje → analýza → report → ověření | otázky Q1… jako požadavky; každá odpověď musí mít zdroj (URL nebo repo/cesta); výsledek `research/<plán>/REPORT.md` + stažené soubory v `research/<plán>/sources/` (nástroj `download`) |
| **refactor** | prostředí → **baseline** (testy projdou před změnou) → analýza → iterace (změna, build, **celé** testy, review) → ověření | baseline i každá iterace musí projít testy; chování se nemění |
| **task** | předpoklady → provedení → **potvrzení výsledku** | pro provozní úkoly (zkompiluj a spusť, commit + push, instalace, deploy, skript); bez požadavků a iterací, jen pár kroků; potvrzení musí mít úspěšný příkaz (exit 0) |

Příznaky ve šablonách: `(run)` příkaz musí projít, `(run-fail)` příkaz musí selhat (stane se
reprodukcí), `(repro)` reprodukce musí projít, `(readcode)` přečíst změněné soubory,
`(sources)` odpovědi se zdrojem, `(selftest)` u etapy iterace: v ní se píše a rozšiřuje selftest
produktu a tinycode ho sám pouští (viz níže), `(doc cesta: sekce)` dokument (cesta s `/` je relativní k
projektu, `{plan}` = název plánu), `(tools: read, write, bash, web)` skupiny nástrojů
fáze (bez příznaku: všechny), `(auto)` kontrolní příkaz kroku spustí tinycode jako první
a model volá jen při chybě. `(review)` ze starších šablon se přijme, ale nic nedělá.

**Plány podle SDLC (iterativně, typ feature):** stav plánu drží tinycode, ne model. Výchozí šablona je
zabudovaná v binárce (není potřeba nic instalovat); přebije ji `~/.tinycode/plan-template.md`
nebo `.tinycode/plan-template.md` v projektu:

```
Požadavky (R1, R2… s akceptačními kritérii; otázky → uživatel)
 ├ Prostředí → Analýza (doc) → Návrh (doc)
 ├ Iterace 1..n:  Implementace → Build (run, auto) → Test (run + selftest) → Code review (readcode)
 ├ Ověření: co hlásí selftest, zbytek model proti akceptačnímu kritériu (verify)
 ├ Nasazení?      volitelné
 └ Dokumentace?   volitelné
```

- *Dotazník:* plán nevzniká volnou prací modelu. tinycode klade otázky po jedné, každou
  v novém malém kontextu, a model odpovídá vyplněním formuláře (jediný nástroj `answer`):
  druh práce → požadavky (u chyby příznak, očekávané chování a jak ji vyvolat) → příkazy
  pro build a testy → iterace → kroky fází ze šablony. Špatnou odpověď tinycode vrátí
  s důvodem; seznam poslaný jako text přečte. Plán pak složí sám.
- *Dokumenty fází po oddílech:* krok, který končí fázi s dokumentem (analýza, návrh,
  root cause, report) a nic nespouští, neběží jako volná práce. tinycode nejdřív dá modelu jedno
  kolo dohledávání pro celý dokument (8 až 24 nahlédnutí podle `step_budget`, nejdéle do zaplnění poloviny kontextu; v projektu
  bez zdrojáků jen web) a nechá si vrátit zjištění. Pak se ptá na jeden oddíl šablony po
  druhém; ty se píšou jen ze zjištění, bez nástrojů. Dokument
  složí a zapíše tinycode a krok uzavře. Když model oddíl nedodá, krok proběhne postaru.
- *Požadavky:* každý má text a `acceptance` (jak to ověřit bez člověka). Nejasnosti model
  dá do `questions` a tinycode se tě na ně zeptá dřív, než plán vznikne; tvoje odpovědi
  jdou s úkolem do každého kroku.
- *Iterace:* model navrhne iterace (`title`, `covers` = id požadavků, `detail`, `test`)
  a tinycode každou sám rozloží na fáze iterace ze šablony. Každý požadavek musí být
  pokrytý iterací, jinak tinycode plán odmítne.
- *Kontroly (tvrdé, nezávislé na poctivosti modelu):*
  - příkazy z dotazníku (`build`: `make`, `test`: `make test`) – příkazy podle
    klíče fáze iterace spouští **tinycode sám**. Build `(auto)` spustí jako první: když
    projde, krok se uzavře bez jediného volání modelu; když ne, model dostane výpis chyby.
    Test spustí, až model ohlásí hotovo;
  - `(run)` bez příkazu v `commands` – krok jde uzavřít jen tehdy, když v něm proběhl příkaz
    s `exit 0`;
  - `(readcode)` – code review jde uzavřít až po přečtení **všech** souborů změněných
    v iteraci; když model při review něco opraví, musí znovu sestavit/otestovat;
  - `(verify)` – tinycode projde požadavky jeden po druhém. Každý dostane model jako
    samostatný úkol, ověří ho nástroji a na konci odpoví na otázku „je splněn? YES/NO“.
    Ruční požadavky (`"manual"`) už nejsou: za běhu plánu nikdo nerozhoduje, nejasnosti
    patří do otázek při plánování.
- *Selftest (test produktu jako celku):* jednotkové testy modely zvládají, ale hotovou věc
  samy nespustí. Šablona proto vyžaduje, aby se produkt uměl zkontrolovat sám: spuštěný
  v režimu selftest přehraje bez člověka pevný scénář (stisky kláves, kliknutí, požadavky,
  argumenty), podívá se, co se stalo, a ke každému požadavku vypíše řádek `R1 PASS` nebo
  `R1 FAIL: důvod`. Technologii šablona neurčuje – u webu je to stránka otevřená s `?selftest`
  v prohlížeči bez okna, u programu argument `--selftest`.
  - Návrh musí mít sekci *Self-test*: čím se selftest spustí, co u každého požadavku udělá
    a co má vidět, kudy jdou řádky ven.
  - Selftest se **nepíše předem**, vzniká spolu s produktem. V kroku Test první iterace,
    kdy už je co spustit, model přidá do produktu režim selftestu, napíše `selftest.sh`
    a příkaz pošle jako `check` u `step_done`. Přijatý příkaz se uloží do plánu a dál už
    se nemění; skript a kód selftestu se v dalších iteracích rozšiřují.
  - Při každém hlášení kroku Test pustí tinycode selftest sám a požadavky iterace musí
    hlásit PASS. Jinak dostane model výpis a seznam požadavků, které neprošly.
  - Požadavek z iterace, která ještě neproběhla, **nesmí hlásit PASS** – to, co
    neexistuje, projít nemůže. Selftest typu `echo R1 PASS; echo R2 PASS` se tak odmítne.
    V poslední iteraci (a u plánu s jedinou iterací) už tahle pojistka nemá co hlídat.
  - V ověření se požadavky s řádkem PASS odškrtnou bez volání modelu. Ostatní dostane model
    k opravě a po jeho hlášení rozhoduje zase selftest, ne odpověď YES.
  - *Obrazovka:* produkt, na který se dá dívat (stránka, okno), uloží v selftestu i obrázek
    `selftest.png`. Když selftest v kroku Test projde, musí se model na obrázek podívat
    (`read_file`) a říct, co na něm je – prázdná, oříznutá nebo rozsypaná obrazovka se
    z řádků PASS nepozná. Pro modely bez vidění se to vypíná přes `plan_look = 0`.
  - Vlastní šablona (`plan-template.md`) selftest dostane, až přidáš příznak `(selftest)`
    k etapě test a sekci *Self-test* do dokumentu návrhu. Šablony z 0.8.0 se samostatnou
    fází `(selftest)` fungují dál postaru (krok, který píše selftest před kódem).
- *Dokumenty fází* `(doc název: Sekce; Sekce)`: analýza zapíše `plans/<plán>.analysis.md`
  (*Current state, Relevant files, Constraints and risks*), návrh `plans/<plán>.design.md`
  (*Structure, Files, Interfaces, Requirements coverage, Self-test*). Fázi nejde uzavřít, dokud dokument
  neexistuje a nemá všechny sekce. Cesty vidí model v deníku a code review se odkazuje na
  návrh. V `plans/<plán>.md` jsou na dokumenty odkazy.
- *Deník:* tinycode u kroku zapisuje čtené/zapsané/upravené soubory a příkazy s výsledkem
  a jako poznámku kroku uloží závěrečnou zprávu modelu. Deník je v plánu a model ho vidí
  v každém požadavku, takže přežije `/compact` i `/plan resume`.
- *Provádění:* viz **Plány krok po kroku** níže.
- *Zobrazení:* checklist podle fází a iterací, stav požadavků, `/todo`, stavový řádek.
  Plán je v `plans/<název>.json` (zdroj pravdy) a `plans/<název>.md` (čitelný, s tabulkou
  požadavků a důkazů).
- *Šablona:* `/plan template` vytvoří `~/.tinycode/plan-template.md` k úpravě
  (`.tinycode/plan-template.md` pro projekt). Sekce `## Phases` (příznaky `?`,
  `(iterative)`, `(verify)`) a `## Iteration stages` (`(run)`, `(auto)`, `(readcode)`, `(selftest)`). Šablona bez
  `(iterative)` fáze = jednoduchý plán jen z kroků; bez sekce `## Phases` = volný plán.

**Limit délky odpovědi (`max_tokens`):** výchozí je 32768 pro Ollamu a 32000 pro Anthropic
(`<profil>.max_tokens` v configu). Když odpověď limit přesto vyčerpá, tinycode to nepřejde:
bez volání nástroje pošle model pokračovat menšími kroky. Uříznuté volání nástroje
(nekompletní JSON) nespustí a vrátí chybu s radou, ať velký soubor píše po částech
(`write_file` s `append: true`). Model má v instrukcích psát kód rovnou do souborů,
ne do přemýšlení.

**Zacyklení:** když model začne generovat stále stejný text (typicky smyčka v přemýšlení),
tinycode stream přeruší a pošle mu pokyn, ať přestane přemýšlet a jedná. Po třech
pokusech to vzdá. V plánovacím režimu odpověď „ano/ok/yes“ v chatu spustí naposledy
uložený plán; jiná zpráva se bere jako připomínka a plán se sestaví znovu.
Když model skončí odpověď jen přemýšlením – bez textu i bez volání nástroje (typické
u malých modelů: „nejdřív se podívám na soubory“ a konec) – tinycode ho až dvakrát
pobídne, ať buď jedná, nebo odpoví.

**Plány krok po kroku:** stav plánu drží tinycode, ne model.
- *Fáze ze šablony* (výchozí: kontrola prostředí → analýza současného stavu → návrh řešení →
  implementace → sestavení → testy → dokumentace). Každý krok má `phase`, `title`, `detail`
  a `done_when`. Plán bez povinné fáze, se špatným pořadím nebo bez `done_when` tinycode
  odmítne a modelu řekne, co opravit. Fáze s `?` (např. `docs?`) je volitelná.
- *Schválený plán je pevný a řídí ho tinycode:* plánovací a prováděcí režim mají každý
  vlastní sadu nástrojů. Při plánování jen formulář `answer` (u otázky na příkazy i čtení souborů); při provádění všechny pracovní nástroje a plánový
  nástroj `step_done` (krok je hotový); s `plan_ask = 1` i `ask_user` (otázka na uživatele). Model nemá čím plán měnit ani čím kroky odškrtávat – plán mění
  jen uživatel (`/todo`). Sady se přepínají jen při vstupu do `/plan` a při schválení, kdy se
  mění i system prompt, takže to nestojí žádný prefill navíc.
- *Krok = samostatná konverzace:* po schválení tinycode zahodí plánovací konverzaci a dává
  modelu kroky po jednom, každý s čistým kontextem: zadání, stav plánu, zprávy předchozích
  kroků a aktuální krok (`step_context = keep` nechává konverzaci běžet dál). Krok končí
  tím, že model zavolá `step_done` se zprávou, co udělal a zjistil (nebo prostě přestane
  volat nástroje a zprávu napíše). Když model dvě odpovědi po sobě jen opakuje volání, která
  už v kroku udělal (i střídavě: A, B, A, B…) a mezitím nezměnil žádný soubor, tinycode
  práci přeruší a sám se zeptá, jestli je krok hotový. Zprávu
  tinycode uloží jako poznámku kroku – další kroky vidí jen ji a deník.
- *Uzavření kroku rozhoduje tinycode,* v tomto pořadí:
  1. kontrolní příkaz kroku spustí sám: buď `commands` podle fáze (build, testy), nebo
     `check`, který model zadá až při `step_done` – jeden shellový příkaz, který dokazuje,
     že je krok hotový (`swift build`, `test -f out.txt`). Při plánování se `check`
     nezadává: je na něj brzo. Popis místo příkazu (text, který `sh` nerozparsuje) tinycode
     odmítne hned; když příkaz selže, model opraví příčinu, nebo zadá správný příkaz;
     neprojde-li, model dostane výpis a pracuje dál;
  2. krok bez příkazu: modelu položí jednu otázku bez nástrojů – „je krok opravdu hotový?
     YES/NO“. Na NE ho pošle zpět do práce;
  3. podmínky šablony (dokument fáze, úspěšný příkaz, přečtené soubory, reprodukce);
  4. `user_check` u kroku: otázka pro uživatele, kterou umí posoudit jen člověk („Otevřelo
     se okno aplikace?“). Odpověď „ne“ s popisem jde modelu jako zadání opravy.
- *Autonomní běh (výchozí, `plan_ask = 0`):* tinycode se na nic neptá a plán vždy dojede
  do konce.
  - Navržený plán se schválí sám. Otázky modelu (`questions`) se kladou jen při přípravě
    plánu, dokud u toho sedíš; po schválení už žádné.
  - Krok smí použít `step_budget` volání nástrojů (výchozí 25). Když je vyčerpá, nebo když
    ho tinycode ani na třetí zprávu neumí uzavřít, **spustí krok znovu** s čistým kontextem
    a pokynem „předchozí pokus nikam nevedl, co dělal, je v deníku – zvol jiný postup“.
    Po třech pokusech krok označí jako nedokončený a plán pokračuje dalším krokem.
  - **Krok, o kterém rozhoduje příkaz (build, test, selftest), se nevzdává nikdy.** Plán
    jde dál, až když příkaz projde. Po vyčerpání `step_budget` pustí tinycode příkaz sám:
    když se jeho výsledek změnil, model pokračuje ve stejné konverzaci a dostane čerstvý
    výpis. Když se nezměnil vůbec, tinycode model zastaví, řekne mu, že se točí v kruhu,
    a krok spustí znovu s čistým kontextem a pokynem zkusit to jinak – a tak pořád dokola.
    Takový běh ukončíš jen sám (Ctrl+C).
  - Co je mimo pracovní složku (workspace), se odmítne bez dotazu; uvnitř složky má model
    volnou ruku.
  - `user_check` se neklade, jen se zapíše.
  - Na konci tinycode vypíše, co zůstalo otevřené: nedokončené kroky, neověřené požadavky
    a co máš zkontrolovat sám.
- *S dotazy (`plan_ask = 1`):* plán schvaluješ ty; u vyčerpaného rozpočtu nebo neuzavíratelného
  kroku rozhodneš (pokračovat, hotovo, přeskočit, pozastavit); model má nástroj `ask_user`;
  `user_check` se ptá tebe; zamítnuté oprávnění plán pozastaví. Neinteraktivně
  (`-p`) se plán místo dotazu pozastaví.
- *Pozastavený plán* (Ctrl-C, chyba spojení, nebo dotaz s `plan_ask = 1`): napiš zprávu – jde
  modelu k aktuálnímu kroku a plán pokračuje – nebo `/plan resume`. `/plan load` plán jen
  načte (pro `/todo`).
- *Deník:* tinycode u aktuálního kroku sám zapisuje, co model udělal (čtené, zapsané a upravené
  soubory, spuštěné příkazy s výsledkem), a ukládá zprávy kroků. Deník je v plánu (`.json`,
  `.md`) a model ho vidí v každém požadavku, takže po `/compact` nebo `/plan resume` ví, co
  se udělalo a proč, bez ohledu na velikost kontextu.
- *Zobrazení:* checklist seskupený podle fází po každé změně, `/todo`, a ve stavovém řádku
  `plan 3/9: <krok>`. Plán se ukládá po každé změně (`.json` je zdroj pravdy, `.md` pro čtení)
  a přežije `/compact` i restart.
- *Šablona:* `.tinycode/plan-template.md` (projekt) nebo `~/.tinycode/plan-template.md`.
  Sekce `## Phases` s řádky `- klíč: Název - popis` určuje vynucované fáze; šablona bez této
  sekce znamená volný plán.

**Instrukce pro projekt:** `TINYCODE.md` v aktuálním adresáři a `~/.tinycode/TINYCODE.md`
se přidávají do system promptu (obdoba `CLAUDE.md`).

**Paměť projektu:** řekni „zapamatuj si, jak se pracuje s funkcí xyz“ a model zavolá
nástroj `remember`. Poznámka se zapíše jako odrážka do sekce `## Notes` v `TINYCODE.md`
v aktuální složce (soubor i sekce se založí, když chybí). Protože se `TINYCODE.md` čte do
system promptu při každém požadavku, model poznámku vidí hned a v každé další session.
Poznámky upravíš nebo smažeš ručně v souboru (nebo to model udělá přes `edit_file`).

**Když TLS nejde (TLS=none build):** nasměruj `anthropic.base_url` na
`http://` TLS proxy na jiném stroji, např. `stunnel` v klientském režimu
(`accept = 0.0.0.0:8443`, `connect = api.anthropic.com:443`) a
`anthropic.base_url = http://proxy:8443`.

### Pracovní složka (autoapprove)

Při startu v nové složce se tinycode zeptá, jestli v ní smí pracovat sám:
`[y]es` platí pro toto sezení, `[a]lways` si složku zapamatuje v `~/.tinycode/trusted`.
Pak platí:
- zápis, úpravy a mazání souborů i příkazy **uvnitř složky** proběhnou bez ptaní;
- **mimo složku** se tinycode ptá vždy. Patří sem zápis jinam, přesměrování `>` mimo
  složku, `cp`/`rm`/`mv` s cestou ven, čtení mimo složku a systémové adresáře, `$HOME`
  a `..` ven;
- **rizikové příkazy** se ptají i uvnitř: `sudo`, `git push`, `ssh`/`scp`,
  `| sh`, `brew install`, `npm -g`, `launchctl`…;
- dočasné soubory jdou do `.tinycode/tmp` uvnitř složky (`TMPDIR`, `TMP`, `TEMP`
  ukazují tam) a model to má napsané v promptu;
- v `-p` režimu platí jen pro složky v `~/.tinycode/trusted`; mimo složku pak
  požadavek rovnou odmítne.

`/trust off` režim vypne, `/trust always` složku zapamatuje, `/trust forget` ji odebere.
`trust_prompt = 0` otázku při startu vypne. `mode = auto` dál schvaluje úplně všechno.

## GitHub: issues a pull requesty (`tinycode --github`)

tinycode umí pracovat na issues repozitáře sám: spustíš ho ve složce repozitáře a necháš běžet.

```sh
cd ~/projekty/muj-projekt
tinycode --github           # hlídá, dokud ho nezastavíš (Ctrl-C)
tinycode --github --once    # podívá se jednou, udělá, co je, a skončí (cron)
```

Potřebuje `git` a přihlášené [`gh`](https://cli.github.com) (`gh auth login`); vlastní token
ani veřejnou adresu ne, na GitHub se jen ptá (každých `github_poll` sekund, výchozí 60).

1. **Založíš issue se štítkem `tinycode`** (štítek se při prvním spuštění založí; jiný název:
   `github_label`). tinycode issue analyzuje – jen čte kód – a rozbor napíše jako komentář.
2. **Odpovíš komentářem** – rozbor se udělá znovu s celou diskuzí. Komentář začínající
   **`/implement`** spustí práci (jde napsat i hned do nového issue, pak se rozbor přeskočí).
   Za příkaz jde napsat druh plánu jako u `/plan` (`/implement feature`, `/implement bug` …);
   bez něj ho vybere model podle toho, k čemu diskuze došla.
3. **Implementace:** z issue a diskuze se udělá plán (`/plan`, druh práce vybere model) a
   provede se bez schvalování. Průběh plánu je vidět v gitu:
   - plán sám je první (prázdný) commit `Plan: … (#N)` na větvi `tinycode/issue-N`; hned se
     pushne a otevře se **draft pull request** s „Closes #N“ a s plánem jako seznamem kroků,
   - každý krok, který něco změnil, je vlastní commit `Step 3: … (#N)` s hlášením modelu
     v těle; pushne se hned a krok se v popisu pull requestu odškrtne,
   - po posledním kroku se draft přepne na hotový pull request. Když plán nedoběhl, zůstane
     draft a v popisu je, kde skončil.
4. **Review:** komentáře, review a poznámky k řádkům v tom pull requestu se zapracují stejným
   způsobem – nový plán, commit a push po každém kroku, na konci komentář s výsledkem.

Jak to drží pohromadě:

- **Git a GitHub dělá tinycode pevnými příkazy** (větev, commit, push, PR, komentáře); model
  dostane jen zadání a pracovní kopii.
- **Každé issue má vlastní worktree** `.tinycode/work/issue-N` – rozdělaná práce v hlavní
  složce zůstane nedotčená. Plány jsou vedle (`issue-N.plans`), do commitu se nedostanou a
  `.tinycode/` se schová před `git status` (`.git/info/exclude`). Po zavření issue se pracovní
  kopie při dalším startu smaže.
- **Stav je na GitHubu, ne lokálně:** každý komentář tinycode začíná skrytou značkou
  `<!-- tinycode seen=… -->`, která říká, na který komentář odpovídá. Po restartu se pozná, co
  je vyřízené; přerušený plán pokračuje tam, kde přestal.
- **Počítá se jen to, co napsal přihlášený uživatel** (`gh`): cizí issues a komentáře se
  ignorují, protože jejich text je pro model zadání.
- **Obrázky v issue jdou s analýzou:** když issue nebo autorovy komentáře obsahují obrázky,
  tinycode si od GitHubu vyžádá vykreslené HTML (`gh api … Accept: application/vnd.github.html+json`),
  kde mají i soukromé obrázky krátkodobě podepsanou adresu, a stáhne je `curl` (jen https) do
  `.tinycode/work/issue-N.images`. Modelu se pošlou nejvýš 4 nejnovější, s poznámkou, odkud
  který je – ale jen když model obrázky umí (Anthropic, nebo `vision` v `/api/show` Ollamy).
  Jinak model dostane jen poznámku, že tam obrázky jsou, a komentář s analýzou to přizná.
- Jedna práce naráz; na macOS se počítač po dobu práce neuspí (`caffeinate`).

## Testy

```sh
make test        # 740 unit kontrol (C) + 305 end-to-end testů proti mock serveru (offline)
make test-live   # TLS na api.anthropic.com + reálný agent proti Ollamě (OLLAMA_URL, OLLAMA_MODEL)
```

Mock server (`tests/mock_server.c`) je napsaný v C a skripty v POSIX `sh`,
takže testy jdou spustit i na samotném G4.

## Architektura

```
main.c        REPL (linenoise), -p režim, signály
commands.c    slash příkazy, /plan, spouštění skillů
github.c      tinycode --github: issues → rozbor → plán → pull request (přes gh a git)
skills.c      načítání SKILL.md, nástroj skill
taskplan.c    strukturované plány: fáze, kroky, kontrola, JSON/MD, checklist
agent.c       historie zpráv, agentní smyčka, /goal, /compact, system prompt
tools/        bash, read/write/edit, list_dir, grep, glob, web/GitHub
repomap.c     mapa projektu (soubory + definice) bez ctags
perm.c        povolování akcí
pdf.c         text z PDF (objekty, streamy, fonty/CMapy, interpret obsahu)
inflate.c     DEFLATE/zlib dekodér (bez zlib)
llm.c         Messages API: stavba requestu, SSE stream → content bloky, retry
sse.c         SSE parser            http.c  HTTP/1.1 klient, chunked, keep-alive
net.c         TCP se select()       tls.h   tls_bearssl.c / tls_openssl.c / tls_none.c
json.c buf.c  JSON a buffery        compat.c  přenositelnost (Tiger)
```

Licence vendorovaných knihoven: BearSSL (MIT, `vendor/bearssl/LICENSE.txt`),
linenoise (BSD-2, `vendor/linenoise/LICENSE`). CA balík z curl.se (Mozilla, MPL 2.0).
