# Migración a C: `sessions-ls`, `tlock`, `tlock-monitor`, `pase`

Targets: **linux-i386**, **linux-x86_64**, **macos-arm64**, **macos-x86_64** (los dos últimos también como *universal2*). Sin frameworks ni runtime.

> **Estado (dic 2026).** La TUI de `sessions-ls` y `pase` quedan en Python.
> Ya implementados: `build/sl-fast` (C, `--count`/`--json`/`--plain`/`--header`,
> sqlite3 del sistema). `tlock` y `tlock-monitor` se movieron a su propio repo
> ([4lb0/tlock](https://github.com/4lb0/tlock)) con su release C, y `pase` a
> ([4lb0/pase](https://github.com/4lb0/pase)).
> `sessions-ls` execa `sl-fast` para los modos no interactivos y conserva Python
> para el picker. La enumeración nativa de procesos (`/proc` / `libproc`) ya
> reemplazó al subproceso `ps`: el piso ahora es `tmux`, no `ps` ni el parseo.

## 0. Resumen y veredicto

- El costo real está concentrado en tres cosas: el bucle de terminal (termios + ANSI, sin ncurses), la **tabla de ancho Unicode** y el **parseo de JSONL**. El resto es plomería conocida (`fork/exec`, `flock`, `sqlite3`, `ps`).
- Números medidos acá (macOS arm64, 1157 procesos): `sessions-ls --json` tarda **250–410 ms en frío** → ~44 ms arranque+imports de Python, ~71–80 ms el `ps`, ~20 ms dos `tmux`, ~8 ms SQLite y 60–100 ms parsear *tails* JSONL. En caliente `collect()` son ~112 ms. Un binario C debería quedar en **8–20 ms** manteniendo `ps` como subproceso, o **~3 ms** leyendo `/proc` en Linux.
- Plan: portar **tlock → tlock-monitor → sessions-ls (plain/json) → TUI → sessions-count** y **no portar `pase`**. `pase` ya consume `sessions-ls --json` como contrato: portar `sessions-ls` le baja el costo sin tocar una línea suya.

## 1. Inventario: qué usa cada binario

| App | LOC | Stdlib / OS | Dificultad |
|---|---|---|---|
| `tlock` | 187 | `flock`, `os.open/fchmod/ftruncate/lseek/write`, `Popen(pass_fds, process_group=0)`, `killpg`, `signal`, `json`, `pathlib`, `sleep` | **Baja** (1,5–2 d) |
| `tlock-monitor` | 431 | `argparse`, `ps -axo`, `shlex.split`, `flock` no bloqueante, `json` in/out, `signal`, `monotonic`, `isoformat`, status atómico | **Baja-media** (2–3 d) |
| `sessions-ls` | 1674 | `argparse`, `subprocess` (`tmux`, `ps`, `ps eww`), `sqlite3` (URI `mode=ro`, CTE recursiva), `json`, `re`, `unicodedata` (`combining`, `east_asian_width`, `NFKD`), `termios`/`tty`/`select`/`os.read`, ANSI a mano, `get_terminal_size`/`which`, `os.stat` (`st_birthtime`), `strptime`/`mktime`/`strftime` | **Media-alta** (10–14 d) |
| `sessions-count` | 90 | Importa `sessions-ls` como módulo y reusa `collect()`; imprime una línea con ANSI de tmux | **Trivial** con `libcore` (0,25 d) |
| `pase` | ~7.300 (16.700 con tests) | Todo lo anterior + **TLS/HTTPS** (`urllib`), TOML (`tomllib`), SQLite con 10 tablas y migraciones, `threading` (analizador background), `hashlib`, `git`/`opencode`/`pi`/portapapeles, TUI de 2.200 líneas con `SIGWINCH` | **Muy alta** (35–50 d) |

### 1.1 Las partes que duelen

1. **TUI / terminal crudo.** No usa ncurses: escribe ANSI a mano (`?1049h`, `?7l`, `?25l`, `[H`, `[K`, `[J`) y pone el tty en raw con `tty.setraw`. Ventaja enorme: sin terminfo el dibujo ya es portable. Lo delicado es el *modo* raw exacto y el parseo de teclas (ESC suelto vs. secuencia partida, `select` de 20 ms).
2. **Ancho Unicode.** `cell_width()`: `combining → 0`, `east_asian_width in ("W","F") → 2`, resto `1`. `wcwidth()` **no** sirve de reemplazo: depende de `setlocale`, cambia entre glibc/musl/macOS y no conoce emoji nuevos.
3. **JSONL.** *Heads* de 64 KB y *tails* de 256 KB, split por líneas, se descarta la primera línea cortada, decode con `errors="replace"` y se camina hacia atrás buscando `type`, `timestamp`, `message.stop_reason`. 30–40 % del tiempo en frío.
4. **`ps` y SQLite.** Dos formatos de `ps` (`pid=,ppid=,lstart=,command=` y `eww -o pid=,command= -p`), `lstart` en hora local con meses en inglés; y una CTE recursiva sobre `session_v2` con fallback a `session`, `query_only=1`, `timeout=2.0`, leyendo una DB **WAL** que otro proceso escribe.
5. **`pase`.** Además: HTTPS con timeouts y fallback de `response_format`, TOML, hilos y 7.300 líneas de producto en evolución. Es el peor candidato: se congelaría.

## 2. Portabilidad por target

### 2.1 Matriz

| Tema | linux-i386 | linux-x86_64 | macos-arm64/x86_64 |
|---|---|---|---|
| libc | glibc i386 (**partial** en Debian 13) o musl | glibc o musl | libSystem |
| `time_t` | **32 bits** en glibc i386; 64 en musl ≥1.2 | 64 | 64 |
| `off_t` | 32 por defecto → `-D_FILE_OFFSET_BITS=64` | 64 | 64 |
| `getopt_long` / `flock` | sí / sí | sí / sí | sí / sí |
| `pipe2`/`ppoll`/`signalfd` | linux sí | sí | **no** |
| `st_birthtime` | no (`statx`) | no | sí |
| TLS (para `pase`) | mbedTLS vendorizado | idem | Security.framework o mbedTLS |

i386 en 2026: Debian 13 "trixie" ya **no** publica kernel ni installer para i386; queda como arquitectura *partial*, usable vía multiarch/chroot sobre amd64. Además **i386 no participó de la transición a `time_t` de 64 bits**. Es un target legítimo pero de segunda clase: sin runners nativos en CI y con toolchain a mano.

### 2.2 Trampas de 32 bits

- `long` es 32 bits en i386 y 64 en LP64 (linux-x86_64 y macOS): **nunca** guardar epoch en ms (`time_updated`) en `long`; usar `int64_t` + `PRId64`. `size_t`/`ssize_t` se imprimen con `%zu`/`%zd`.
- `time_t` de 32 bits → `mktime`/`timegm` desbordan después de 2038-01-19. En glibc i386 compilar con `-D_TIME_BITS=64 -D_FILE_OFFSET_BITS=64` (glibc ≥ 2.34, kernel ≥ 5.1); musl ≥ 1.2 ya es 64 bits siempre.
- `struct stat`: `st_mtim` (Linux) vs `st_mtimespec` (macOS) → aislarlo en `core/fs.h`.
- Nada de `strlcpy`/`strlcat` (glibc solo desde 2.38) ni `qsort_r` (firma distinta en glibc vs BSD).

### 2.3 Locale y ancho

**Regla de oro: no llamar `setlocale()` nunca.** Todo el texto es UTF-8 y el trabajo Unicode pasa por `utf8proc`, así el resultado no depende del entorno. Eso implica no usar `wcwidth`, `mbrtowc` ni `strftime("%a"/"%b")` para `lstart` (se parsea a mano, igual que Python, cuyo `strptime` es locale-independiente).

## 3. Build y distribución

### 3.1 Base: Makefile

Cuatro binarios y ~20 archivos: un `Makefile` de 50 líneas es más claro y cross-compila sin fricción. CMake solo si `pase` entra (muchos targets y tests); Meson agrega Python al build, que es justo lo que se quiere sacar. Vendorizar **todo** evita `pkg-config` al cross-compilar:

```make
CC     ?= cc
CSTD   := -std=c11 -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64
WARN   := -Wall -Wextra -Wshadow -Wconversion -Wno-sign-conversion
INC    := -Isrc -Ithird_party/sqlite -Ithird_party/utf8proc -Ithird_party/yyjson
SQLITE := -DSQLITE_THREADSAFE=0 -DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_DQS=0
CORE   := $(wildcard src/core/*.c) third_party/sqlite/sqlite3.c \
          third_party/utf8proc/utf8proc.c third_party/yyjson/yyjson.c
bin/sessions-ls: $(CORE) $(wildcard src/sessions_ls/*.c)
	$(CC) $(CSTD) $(WARN) -O2 -g $(INC) $(SQLITE) -o $@ $^ -lm
```

Dependencias: `sqlite3.c` (amalgamation, dominio público), `utf8proc` y `yyjson` (MIT). `utf8proc_map(..., UTF8PROC_CASEFOLD|UTF8PROC_DECOMPOSE|UTF8PROC_STRIPMARK)` ≡ `fold_text()` y `utf8proc_charwidth()` da 0/1/2 con la convención de `cell_width()`. Para escribir JSON, writer propio (~150 líneas) que copie el formato de `json.dumps`.

### 3.2 Linux estático (musl)

Resuelve de un saque: i386 sin `time_t` de 32 bits, sin depender de la versión de glibc, binario único de ~1,2–2 MB con sqlite adentro.

```bash
zig cc -target x86_64-linux-musl -static -O2 ...   # x86_64
zig cc -target x86-linux-musl    -static -O2 ...   # i386 (sí, "x86", no "i386")
```

`zig cc` trae libc de cross para ambos targets sin instalar nada; la alternativa clásica es `musl-cross-make` (`x86_64-linux-musl-gcc`, `i686-linux-musl-gcc`). Con musl estático `getaddrinfo` usa el resolver interno e ignora `nsswitch.conf`: irrelevante para `sessions-ls`/`tlock`, aceptable para `pase`.

### 3.3 macOS universal2 sin runner Intel

```bash
clang -arch arm64 -arch x86_64 -mmacosx-version-min=11.0 -O2 ...
lipo -archs bin/sessions-ls        # => x86_64 arm64
```

Un solo `clang` con dos `-arch` ya produce el universal (compila dos veces y lipa). `-mmacosx-version-min=11.0` es el piso razonable para arm64; en CMake sería `-DCMAKE_OSX_ARCHITECTURES="arm64;x86_64"`.

El linker aplica firma *ad-hoc* en arm64: un binario compilado local corre. Descargado por red, macOS 15 lo bloquea por cuarentena, y ahí hace falta firmar con Developer ID + `--options runtime` y notarizar (`codesign --force --timestamp --options runtime --sign …`, `ditto -c -k`, `xcrun notarytool submit --wait`). Si la distribución es "cloná y compilá", nada de esto hace falta.

### 3.4 CI

```yaml
on: [push, pull_request]
jobs:
  linux:
    runs-on: ubuntu-24.04
    strategy: {matrix: {t: [x86_64-linux-musl, x86-linux-musl]}}
    steps:
      - uses: actions/checkout@v4
      - uses: mlugg/setup-zig@v2
      - run: make CC="zig cc -target ${{ matrix.t }}" CFLAGS=-static -j
      - if: matrix.t == 'x86-linux-musl'
        run: |
          sudo apt-get install -y qemu-user-static && qemu-i386 bin/sessions-ls --version
          docker run --rm --platform linux/386 -v "$PWD:/w" -w /w i386/debian:trixie \
            sh -c 'apt-get update && apt-get install -y build-essential procps tmux && make test'
  macos:
    runs-on: macos-15            # arm64; el slice x86_64 se prueba con Rosetta
    steps:
      - uses: actions/checkout@v4
      - run: make macos-universal && lipo -archs bin/sessions-ls && arch -x86_64 bin/sessions-ls --version
```

`macos-13` fue retirado (dic-2025); el runner Intel ahora es `macos-15-intel` y **desaparece en otoño de 2027**, así que el universal2 se construye en arm64 y el slice x86_64 se prueba con Rosetta (o en un job Intel marcado *no bloqueante*). Ubuntu no publica imágenes i386 desde 20.04 y su toolchain i386 es frágil → `zig cc` + contenedor `i386/debian` es el camino con menos sorpresas; QEMU hace los tests lentos pero suficientes.

## 4. Arquitectura recomendada

**Una `libcore` chica + un `main.c` fino por herramienta.** Los cuatro binarios comparten el 80 % del código (ps, exec, JSONL, ancho, tiempo, paths); separarlos haría divergir el comportamiento justo donde hay que mantenerlo idéntico.

```
src/core/          str, path, fs, exec, proc, json, jsonl, db, txt, term, timef
src/sessions_ls/   main, index_opencode, index_claude, index_pi, match, collect,
                   render, picker
src/tlock/  src/tlock_monitor/  src/sessions_count/   (un main.c cada uno)
tests/             golden/, fixtures/, pty_harness.c, fuzz_jsonl.c
third_party/       sqlite/ utf8proc/ yyjson/
```

```c
typedef struct { char **argv; int argc, pid, ppid; double started; } sl_proc;
bool sl_ps_snapshot(sl_proc **out, size_t *n);      /* ps -eo pid=,ppid=,lstart=,command= */
int  sl_run_capture(char *const argv[], int timeout_ms, char **out, int *rc);
bool sl_tail_lines(const char *path, size_t limit, sl_lines *out);
```

### 4.1 Orden de migración (y por qué)

1. **`tlock`** — 187 líneas y `tests/test_tlock.py` ya acepta `TLOCK_BIN=...`: el suite existente valida el binario C **sin escribir un test nuevo**. Obliga a resolver `flock`, `fork/exec`, `pass_fds` (fd sin `O_CLOEXEC`), `setpgid` + `killpg`, reenvío de señales y `128+signo`.
2. **`tlock-monitor`** — agrega `ps`, `shlex.split` y JSON de salida; se valida con `diff <(./tlock-monitor --once --json) <(bin/tlock-monitor --once --json)`.
3. **`sessions-ls --plain`/`--json`** — es el hot path (lo llama `pase` cada segundo y el status bar de tmux cada pocos segundos) y `--json` ya es contrato estable: se puede diffear contra Python con fixtures.
4. **TUI de `sessions-ls`** — picker sobre `core/term`; se prueba con PTY.
5. **`sessions-count`** — 20 líneas de `main` sobre `collect()`.
6. **`pase`** — no, salvo pedido explícito (ver §5).

## 5. Estrategias incrementales y alternativas

**Strangler:** el binario C se instala al lado del script Python y se compara con el *golden harness* (§6.6) antes de mover el symlink. No hay big-bang: cada herramienta se corta cuando su diff es cero. Para `pase`, el contrato `sessions-ls --json` ya desacopla: portar `sessions-ls` es una mejora *drop-in* sin tocar `pase`. Si algún día molesta el resto, el paso intermedio barato es una `.so`/`.dylib` de 40 KB con `cell_width` + `fold_text` + JSONL cargada por `ctypes`, no una reescritura.

| Alternativa | Pro | Contra | Veredicto |
|---|---|---|---|
| **Rust** | memoria segura, `rusqlite` bundled, `crossterm`, `unicode-width`, musl estático, universal2 con `lipo` | reescritura completa, toolchain pesada, i386 vía `i686-unknown-linux-musl` + `cargo-zigbuild` | mejor opción *si* se acepta reescribir; no es lo pedido |
| **Go** | `GOOS=linux GOARCH=386` y `darwin/{arm64,amd64}` oficiales, estático, `x/sys/unix` cubre termios/flock | 2–3 MB, `lipo` manual para universal2, runtime/GC de más | buena segunda opción |
| **Zig** | cross-compile nativo a los 4 targets, interoperable con C | std en movimiento, comunidad chica | atractivo para *empaquetar* el C, no para reescribir |
| **Nuitka / PyInstaller** | no se reescribe nada | empaqueta CPython: i386 pide Python 32-bit (difícil en 2026), universal2 no soportado (hay que lipar dos builds), arranque 30–80 ms (no arregla el problema), 8–25 MB | no resuelve el objetivo |
| **PyOxidizer** | binario único con CPython | sin releases recientes, mismo piso de arranque | descartado |
| **Quedarse en Python** | cero riesgo, sigue evolucionando | 250–410 ms por invocación en el status bar y en `pase` | correcto **solo** para `pase` |

## 6. Riesgos y trampas concretas

### 6.1 Tiempo y números
- `parse_ps_lstart`: `sscanf("%3s %3s %d %d:%d:%d %d")` + tabla de meses en inglés + `mktime` con `tm_isdst = -1`. No usar `strptime` (locale). macOS imprime el día con espacio (`Dec  9`).
- `parse_iso`: `ts[:19]` + `timegm()` (glibc, musl y macOS), ignorando sufijos `Z` y offsets igual que Python.
- `mktime` puede devolver `-1` legítimamente (1969-12-31 23:59:59): chequear `errno`, no el valor. `human_age` trunca (`int()`), no redondea.
- Floats de `--watch`/`--interval`: `strtod` respeta `LC_NUMERIC`; como no llamamos `setlocale` queda en "C". Si se habilitara locale, parsear a mano.

### 6.2 Unicode
- **No** usar `wcwidth` (depende de locale y de la versión de libc). Opciones: (a) `utf8proc_charwidth` (recomendado); (b) generar una tabla de rangos desde `unicodedata` de Python en build-time y commitearla, que garantiza paridad exacta con la versión de Python actual, emoji incluidos. Si aparece un diff de ancho, la tabla generada es el *fallback* determinista.
- `east_asian_width` solo cuenta `W`/`F` como 2: los *ambiguous* (`○`, `…`, `─`, `❯`) son 1. `utf8proc` coincide; verificarlo con golden.
- `fold_text` = NFKD → quitar `Mn` → `casefold`, y `casefold` no es `tolower` (`ß`→`ss`): usar `UTF8PROC_CASEFOLD`.
- Bytes inválidos: Python los pasa como *surrogateescape* y los reescribe intactos; en C pasan intactos por copia. Contarlos como ancho 1 por byte.

### 6.3 Terminal
- Implementar el raw **de Python 3.15** en vez de `cfmakeraw(3)`: limpia `IGNPAR|PARMRK|INPCK|ISTRIP|INLCR|IGNCR|ICRNL|IXON|IXANY|IXOFF`, `OPOST`, `ECHO|ECHOE|ECHOK|ECHONL|ICANON|IEXTEN|ISIG|NOFLSH|TOSTOP`, deja `CS8`, `VMIN=1/VTIME=0`. `cfmakeraw` difiere entre glibc y macOS.
- Restaurar el tty en **todas** las salidas: `atexit` + handler de `SIGINT`/`SIGTERM` que haga `tcsetattr` y `_exit(128+sig)`. Si no, un Ctrl-C deja la terminal rota.
- Tamaño: replicar el orden de `shutil.get_terminal_size` → `COLUMNS`/`LINES` del entorno, si no `ioctl(TIOCGWINSZ)` sobre **stdout**, si no `(100,30)`; más `width < 50 → color off` y `budget = max(20, width-1)`.
- `SIGWINCH`: `sessions-ls` no lo necesita (redibuja cada 1 s), `pase` sí. En macOS no hay `signalfd`/`ppoll`: *self-pipe* o bandera + `select` con timeout. `select` puede volver `EINTR` por `SIGCHLD`/`SIGWINCH`: reintentar siempre.
- `sessions-ls | head -1`: definir el comportamiento. Hoy Python puede terminar en `BrokenPipeError` (exit 120) según tamaño y versión; en C conviene `signal(SIGPIPE, SIG_IGN)` y salir limpio en `EPIPE`. No replicar el traceback: es un bug, no un contrato. Un solo `write_all(1, …)` por frame, sin mezclar `printf`.

### 6.4 SQLite
- `sqlite3_open_v2(path, &db, SQLITE_OPEN_READONLY|SQLITE_OPEN_URI, NULL)` con `"file:…?mode=ro"`, `PRAGMA query_only=1` y `busy_timeout(db, 2000)` (equivalente al `timeout=2.0` de Python).
- DB en **WAL** abierta en solo-lectura: crear el `-shm` requiere permiso de escritura en el directorio y sin él puede dar `CANTOPEN`/`BUSY` (desde SQLite 3.22 hay soporte de shm en memoria, solo si el `-wal` existe y hay una única conexión). Con directorio de solo lectura, `&immutable=1` (pierde el refresco). Probar este caso explícito.
- Copiar la CTE recursiva **verbatim** y el fallback a `session`; como Python accede por nombre (`root_id`, `time_busy`…), fijar el orden del `SELECT` y mapear índices explícitos en C.
- Timestamps en **milisegundos**: `sqlite3_column_int64` y `/1000.0`; `NULL` → `0`, igual que `s.get(...) or 0`. El sort final por `activity` **debe ser estable** (Python `sort` lo es): mergesort o desempate por índice original.

### 6.5 `ps`, subprocesos y paths
- Mantener `ps` como subproceso al principio (comportamiento idéntico, riesgo cero); el fast path nativo (`/proc/<pid>/{stat,cmdline}` en Linux, `sysctl KERN_PROCARGS2` en macOS) es optimización posterior y opcional.
- `ps -eo …` en Linux trunca `command` a ~4 KB y rompe si un argv tiene `\n`; macOS no. Aceptable: ya pasa hoy. `ps eww` para leer `TMUX_PANE` solo funciona sobre procesos del mismo usuario (en Linux `/proc/<pid>/environ` también): mismo límite que Python.
- `shlex.split` (monitor): tokenizador POSIX de ~60 líneas (comillas simples/dobles, `\`, sin comentarios); un diff contra `shlex` en CI lo cubre.
- `subprocess.run(timeout=5)`: `fork`+`pipe`+`poll` con deadline, `SIGKILL` al grupo al vencer, `waitpid` con `EINTR`; devolver `""` si `rc != 0` o `ENOENT` (como `run()`). `shutil.which` ≠ `execvp`: escanear `PATH` con `access(X_OK)`.
- `normpath` colapsa `//` y `.`/`..` sin tocar el FS; `realpath` resuelve symlinks. No confundirlos (`pi_project_dir` usa `realpath`, `claude_project_dir` usa `normpath` + `dirname`). `st_birthtime`: `st_birthtimespec` en macOS, `statx(STATX_BTIME)` en Linux y si no, `mtime`.

### 6.6 Paridad de salida y tests
- `json.dumps(..., indent=2, ensure_ascii=False)`: 2 espacios, `": "`, `[]`/`{}` en una línea, UTF-8 crudo, escapes `\u00XX` solo para controles. `json.dumps(1.0)` imprime `1.0` (no `1`): revisar cada campo float antes de decidir `%g`.
- `tlock` escribe el meta compacto (`", "`/`": "`) y **el orden de claves importa** para el diff byte a byte: `pid`, `started_at`, `cwd`, `cmd`. Líneas JSONL inválidas se saltean, no abortan el archivo.
- **Fixtures + shims de PATH**: `sessions-ls` ya respeta `SESSION_LS_OPENCODE_DB`, `SESSION_LS_CLAUDE_DIR` y `SESSION_LS_PI_DIR`; sumando un `ps` y un `tmux` de juguete al frente del `PATH` (scripts que `cat`ean tablas grabadas) el entorno es determinista **para Python y para C**. Es la pieza que habilita todo lo demás.
- **Golden diff**: mismo entorno, `python3 sessions-ls --json | jq -S` vs `bin/sessions-ls --json | jq -S`; ídem `--plain` (normalizando la edad) y `--header`. En el monitor, `--once --json` completo.
- **PTY harness** (`openpty` + `TIOCSWINSZ` + teclas + leer frames): comparar frames normalizando reloj y spinner. Probar `q`, `/texto`, flechas partidas (`ESC`, 20 ms, `[A`), `Enter` y resize.
- **Sanitizers**: `-fsanitize=address,undefined` en linux-x86_64, valgrind en el job Intel, `scan-build` como extra; **fuzz** del reader JSONL y de `parse_keys`. `make test` corre bajo `tlock`, nunca en background.

## 7. Plan por fases

| Fase | Entregable | Días (1 dev) |
|---|---|---|
| 0 | `docs/` + esqueleto de `libcore` (str, path, exec, json, timef) y CI compilando los 4 targets | 3 |
| 1 | `tlock` C verde contra `tests/test_tlock.py` (`TLOCK_BIN`) | 2 |
| 2 | `tlock-monitor` C con `--once --json` idéntico | 3 |
| 3 | `sessions-ls` C: `--json` y `--plain` idénticos con fixtures | 5 |
| 4 | `sessions-ls` C: TUI (raw, keys, draw, jump) + PTY tests | 4 |
| 5 | `sessions-count` + empaquetado (musl estático, universal2, checksums) | 2 |
| 6 | Endurecimiento: ASan/valgrind/fuzz, docs de build, release automatizado | 3 |
| **Total** | 4 binarios × 4 targets | **~22 d** (±30 %) |
| 7 (opcional) | `pase` sin LLM (TOML propio, SQLite, TUI, readers) | 25–30 |
| 8 (opcional) | `pase` con LLM: mbedTLS + cliente HTTP + JSON schema | 8–12 |

Al final de la fase 3 ya se puede reemplazar el binario en el status bar de tmux y en `pase` (que solo consume `--json`), con vuelta atrás trivial.

## 8. Decisiones abiertas

1. ¿`pase` queda en Python? (recomendado sí, hasta que el resto esté estable).
2. ¿Distribución firmada/notarizada o "compilá vos"? Cambia el release y la necesidad de Developer ID.
3. ¿Se acepta perder la abreviatura de flags de `argparse` (`--pl` por `--plain`)? Si importa, el parser a mano debe soportar prefijos únicos.
4. ¿`ps` subproceso (paridad) o `/proc`/`sysctl` (velocidad)? Sugerido: subproceso al principio, nativo tras `#ifdef` recién en la fase 6.
