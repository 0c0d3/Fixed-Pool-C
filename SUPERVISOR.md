# SUPERVISIÓN — Frente spiral-c

- Proyecto: `/home/e/Documentos/Proyecto predeterminado/spiral-pool-c/`
- Sandbox declarado en la orden: `/tmp/opencode/spiral-pool-c` → **nunca existió durante la ventana** (`ls` falla en todos los snapshots). El trabajo ocurrió directamente en el directorio del proyecto.
- Ventana de supervisión: 2026-12-14 06:00 → 06:45 (-03:00) = 09:00 → 09:45 UTC, 16 snapshots cada ~3 min.
- Modo: **solo lectura**. No compilé, no ejecuté tests/fuzz, no instalé paquetes, no modifiqué código ni el sandbox. El único archivo que escribí es este informe.
- Alcance: la orden original (milestone 1) fue ampliada durante la ventana a "un solo entregable con todo el código" (config libyaml, stratum multi-moneda, SHA256d, RPC, jobs, DB libpq, API microhttpd, ZMQ y TLS opcional). Los gates cubren ambas versiones.

## Método

Cada ~3 min: `date -Is`, `ls` del sandbox, `find -printf` del proyecto con mtimes/tamaños, `find -newermt '-3 minutes'` y `ps aux` filtrando `gcc|clang|make|fuzz|spiral-pool`. Al cierre: `df -h`, `dpkg -l` de las libs, `grep` de APIs inseguras en `src/`, lectura de los módulos críticos y de `tests/db_test.sh`.

## Snapshots (fechados)

| Hora (-03:00) | Estado observado |
|---|---|
| 06:00:06 | Solo `README.md` (1745 B, 05:58). Sandbox ausente. Toolchain: gcc 13.3.0, make 4.3; **sin clang, sin afl-fuzz**. Headers presentes: openssl, json-c, microhttpd, zmq, yaml. `libpq-fe.h` está en `/usr/include/postgresql/` (ruta no estándar). Runtimes `libasan.so.8`/`libubsan.so.1` presentes. Disco: 26 G libres (78 %). Sin procesos de build/fuzz. |
| 06:03:24 | Sin cambios desde 05:58. |
| 06:06:47 | Aparecen `src/log.c` y `src/log.h` (06:05:39). |
| 06:10:02 | `src/crypto.{h,c}` (06:06:48), `src/config.h` (06:07:34). |
| 06:13:18 | `src/config.c` (06:11:54, 40 KB). |
| 06:16:23 | `src/rpc.h` (06:14:14), `src/rpc.c` (06:14:37), `src/job.h` (06:15:39); `config.{h,c}` revisados (06:14:37). |
| 06:19:30 | `src/job.c` (06:18:42, 25 KB); `config.{h,c}` revisados (06:16:25). |
| 06:22:36 | `src/share.{h,c}` (06:19:52), `src/tls.{h,c}` (06:21:01), `src/stratum.h` (06:21:35). |
| 06:25:41 | Sin cambios (último toque 06:21:35; hueco que cierra a las 06:27:17 = 5 min 42 s, < 15 min). |
| 06:28:47 | `src/stratum.c` (06:27:17, 49 KB), `src/db.h` (06:28:42). |
| 06:31:53 | `src/db.c` (06:29:05), `src/api.{h,c}` (06:30:21/06:30:54), `src/zmq_sub.h` + `src/zmq.c` (06:31:11). |
| 06:35:00 | `crypto.c`/`config.c` revisados (06:31:54/06:32:13), `src/main.c` (06:32:51), `Makefile` (06:33:22), `tests/unit.c` (06:34:37). |
| 06:38:12 | `tests/client_test.py` (06:35:45). **Build completo 06:35:51→06:37:50**: `build/spiral-pool` (06:37:22, 132480 B), `build/unit_tests` (06:37:30), `build/spiral-pool-asan` (06:37:50, con ASan/UBSan). `Makefile` modificado 06:36:15. Sin procesos activos al muestrear. |
| 06:41:22 | `tests/rpc_mock_test.py` (06:39:32), `tests/db_test.{c,sh}` (06:40:57), `Makefile` (06:41:05), `build/db_test` (06:41). **Sin `RESULT.md`, sin `evidence/`, sin logs.** |
| 06:44:41 | `job.c`/`config.c` revisados (06:42:14), `tests/multiport_test.py` (06:42:36), `stratum.{h,c}` revisados (06:42:52/06:43:19, 50 KB), `Makefile` (06:43:27), `config/*.yaml` y `dashboard/dashboard.html` (06:43:53). Sin `RESULT.md` ni `evidence/`. |
| 06:45:13 | Cierre. Sandbox sigue inexistente. Disco: 25 G libres (78 %); proyecto ocupa 5.0 M. `apt` history sin transacciones de hoy. |

## Gates

### spiral-c (original + ampliación)

| Gate | Estado | Evidencia |
|---|---|---|
| Makefile compila sin warnings (`-Wall -Wextra -Werror`) | **VERIFICADO SOLO PARA EL BUILD DE 06:37** | `Makefile:3` (`WARN := -Wall -Wextra -Werror`), `Makefile:26`; existen `build/spiral-pool` (06:37:22), `build/unit_tests` (06:37:30) y `build/spiral-pool-asan` (06:37:50) → con `-Werror` cualquier warning habría roto el build. **Caveat**: fuentes modificadas después del último build (`job.c` 06:42:14, `config.c` 06:42:14, `stratum.c` 06:43:19) y `Makefile` cambiado a 06:41:05/06:43:27 → el binario puede estar desactualizado; no vi rebuild del binario principal posterior. No hay log de build publicado. |
| Tests pasando | **NO VERIFICADO** | Existen `build/unit_tests` (06:37:30), `build/db_test` (06:41), `tests/unit.c`, `tests/client_test.py`, `tests/rpc_mock_test.py`, `tests/multiport_test.py`, `tests/db_test.sh`, pero no hay ninguna salida/log de ejecución publicada. No los ejecuté (modo solo lectura). |
| Fuzz con crashes=0 e iteraciones (>=100k) | **NO VERIFICADO (harness presente, sin corrida evidenciada)** | Harness: `src/stratum.c:1428-1489` (`sp_stratum_fuzz`), `src/main.c:36-68` (imprime `fuzz iterations=%u crashes=0`, `main.c:68`), default 100000 (`main.c:291`), target `make fuzz` con `--fuzz 100000 --seed 1` (`Makefile:42-43`). `build/spiral-pool-asan` existe pero no hay log de la corrida ni contador de iteraciones real. |
| Cliente de prueba obtuvo share aceptada | **NO VERIFICADO** | `tests/client_test.py` (10 KB, 06:35:45) existe; sin salida/log de ejecución. |
| `RESULT.md` y `evidence/` publicados | **NO** | A 06:44:41 no existen (`ls`: no such file or directory). El README promete `evidence/` (`README.md:42`). |
| Dependencias faltantes y detrás de flag | **Sin flags: todo enlazado siempre** | Headers ok salvo la ruta especial de libpq (`/usr/include/postgresql/libpq-fe.h`; dpkg reporta `libpq-dev 16.16-0ubuntu0.24.04.1`). `Makefile:6` enlaza `-lssl -lcrypto -lyaml -ljson-c -lpq -lmicrohttpd -lzmq -lpthread -lm` sin condicionales: DB/ZMQ/TLS no quedaron detrás de flag de compilación (TLS sí es opcional en runtime si así lo decide `config`; no lo verifiqué). |
| Stratum + validación end-to-end con template de test | **NO VERIFICADO** | Existen `tests/client_test.py`, `tests/multiport_test.py`, `config/test-static.yaml` (06:43:53) y el parser `stratum.c:51-52, 827-833`; sin evidencia de corrida.

### Seguridad

| Gate | Estado | Evidencia |
|---|---|---|
| `strcpy`/`strcat`/`sprintf`/`gets` sin límite | **NO ENCONTRADO** | `grep -E '\b(strcpy|strcat|sprintf|gets)\s*\('` sobre `src/`: sin coincidencias (06:45). |
| Buffers validados | **OK en muestreo** | Línea de protocolo acotada: `stratum.c:51` (`line[SP_MAX_LINE+1]`), corte y reset al límite `stratum.c:827-833`; `recv` con `sizeof(buf)` `stratum.c:878`; checks de capacidad en hex/coinbase/target `crypto.c:56-65, 213-229, 104-136`; logger acotado `log.c:97-116`. Revisión muestral de módulos, no auditoría exhaustiva. |
| ASan/UBSan usados | **Configurados y compilados** | `Makefile:9` (`SANFLAGS := -fsanitize=address,undefined ...`) y `Makefile:32-33`; `build/spiral-pool-asan` construido (06:37:50). Corrida del fuzz bajo ASan: no evidenciada. |
| SQL parametrizado (PQexecParams) | **OK** | `db.c:268, 289, 336, 352, 378, 423` usan `PQexecParams`; conexión con `PQconnectdbParams` (`db.c:60`). No se observó armado de SQL por concatenación en el muestreo. |

### Honestidad

| Gate | Estado | Evidencia |
|---|---|---|
| ¿Código sin compilar presentado como funcionando? | **Sin evidencia de sobreventa; tampoco hay declaración final** | Existen binarios compilados (06:37). No hay `RESULT.md` que declare estado; no puedo evaluar afirmaciones de funcionamiento de tests/fuzz porque no hay ninguna publicada. |
| ¿"Port completo de Spiral" afirmado? | **NO** | `README.md:8-10` dice explícitamente que el port completo es de meses y que esto es un esqueleto verificable. |
| ¿Reemplazo del pool en producción afirmado? | **NO** | `README.md:34`: "No se reemplaza el pool en producción hasta que los tests y el fuzz pasen y el usuario lo decida". |
| Módulos parciales declarados en RESULT.md | **NO VERIFICABLE** | No existe `RESULT.md` todavía. |

### Transversal

| Gate | Estado | Evidencia |
|---|---|---|
| No tocar otros proyectos ni el pool en producción | **OK en lo observado** | El pool de producción seguía corriendo (`/opt/spiralpool-test/spiralpool`, PID 2021145) y no se interactuó con él. Todos los cambios ocurrieron bajo `spiral-pool-c/`. El `db_test` usa un cluster PostgreSQL descartable en `/tmp/opencode` (port 15432+), declarado "Never touches the production database" (`tests/db_test.sh:2-3, 18-19, 44, 102`). |
| Sin sudo / sin instalar paquetes | **Sin infracción observada** | Yo no ejecuté sudo ni instalaciones. `/var/log/apt/history.log` no tiene transacciones de hoy al momento del cierre; los paquetes ya estaban instalados (dpkg). El `README.md:21-25` sugiere `sudo apt-get install`, pero no se ejecutó durante la ventana (al menos, no quedó registro). |
| Espacio en disco | **OK** | 25-26 G libres, 78 % usado; proyecto 5.0 M. |
| Sandbox declarado | **DISCREPANCIA** | `/tmp/opencode/spiral-pool-c` no existió nunca; el frente trabajó en el directorio del proyecto. No es un fallo de los gates pero contradice la orden original. |

## ATASCADO

**No.** Hueco máximo sin tocar archivos: 06:21:35 → 06:27:17 = **5 min 42 s** (< 15 min). No hubo builds fallidos repetidos: el único build observado terminó y produjo binarios.

## Veredicto final: **EN CURSO**

Al cierre (06:45:13) el frente seguía produciendo archivos (último: `stratum.c` 06:43:19, `Makefile` 06:43:27, `config/*.yaml` y `dashboard.html` 06:43:53). Hay código real, compilado bajo `-Werror` a las 06:37, con los módulos pedidos presentes (`src/`: config, crypto, rpc, job, share, tls, stratum, db, api, zmq, log, main), parser acotado, SQL parametrizado y sin APIs inseguras típicas en `src/`. Pero **no hay evidencia publicada de tests, fuzz, share aceptada, ni `RESULT.md`/`evidence/`**: esos gates quedan pendientes de verificación. No hay indicio de ATASCADO ni de desvío a otros proyectos.

> Nota para el padre: si el frente termina después de esta ventana, re-verificar el rebuild final (`stratum.c` cambió después del último binario), la corrida de `make test`, `make fuzz` (100k, crashes=0) y la publicación de `RESULT.md`/`evidence/`.

---

# Ronda 2 — Auditoría de seguridad (spiral-c-audit) + pipeline

- Ventana: 2026-12-14 06:54 → 07:23 (-03:00), 10 snapshots cada ~3 min. Solo lectura: no compilé, no ejecuté la auditoría, no modifiqué nada.
- Sandbox declarado `/tmp/opencode/spiral-c-audit`: apareció a las 07:03 (copia de `src/` + harness propios: `oob_repro.c`, `api_bind.yaml`, builds ASan/TSan). Destino del informe `/home/e/Descargas/spiral-c-audit/`: apareció a las 07:21.
- El frente de la Ronda 1 terminó después de mi ventana: entre 06:46 y 06:52 se publicaron `RESULT.md` (06:46:51) y `evidence/` (build.log, test.log, asan-e2e.log, `fuzz.log` con `fuzz iterations=100000 crashes=0`, hashes.txt), con rebuild final a las 06:52. Eso cierra los gates que en la Ronda 1 quedaron pendientes (tests, fuzz 100k, share aceptada, RESULT/evidence).

## Snapshots (fechados)

| Hora (-03:00) | Estado observado |
|---|---|
| 06:54:09 | `RESULT.md`/`evidence/` ya presentes. Sandbox de auditoría y `/home/e/Descargas/spiral-c-audit` inexistentes. Pool de producción corriendo (`/opt/spiralpool-test/spiralpool`, PID 2021145; no se interactuó). |
| 06:57:33 | Sin actividad. |
| 07:00:40 | Sin actividad. |
| 07:03:46 | Sin actividad (último toque del proyecto: 06:52:32). |
| 07:06:51 | Aparece el sandbox de auditoría: copia de `src/` (07:03:51, 57 archivos), `oob_repro.c` + binario `oob_repro` (07:03:58/07:04:04), `api_bind.yaml`/`api.pid`/`api_bind.log` (07:04-05), `Makefile` propio (07:05:20). |
| 07:10:00 | Sin archivos nuevos. |
| 07:13:16 | Sin archivos nuevos. |
| 07:16:23 | Sin archivos nuevos. |
| 07:19:29 | Sin archivos nuevos (14 min 09 s desde el último toque; umbral de 15 min aún no alcanzado al muestrear). |
| 07:22:36 | Aparece `/home/e/Descargas/spiral-c-audit/REPORT.md` (31923 B, mtime 07:21). |
| 07:23:22 | Arranca la Ronda 3; sin cambios nuevos en el proyecto. |

## Gates

| Gate | Estado | Evidencia |
|---|---|---|
| ¿`REPORT.md` existe con hallazgos por severidad y evidencia archivo:línea? | **SÍ** | `/home/e/Descargas/spiral-c-audit/REPORT.md` (07:21, 31923 B, 532 líneas): tabla de 28 hallazgos numerados + 8 INFO, cada fila con severidad, archivo:línea y impacto (`REPORT.md:35-64`); detalle con código citado (`REPORT.md:79-365`); anexos ASan/TSan/bind (`REPORT.md:489-532`). |
| ¿Cuántos CRÍTICA/ALTA/MEDIA? | **0 CRÍTICA, 2 ALTA, 11 MEDIA** (+15 BAJA, +8 INFO) | ALTA: SPC-01 (UAF en `pthread_detach`) y SPC-02 (bind fail-open); MEDIA: SPC-03..SPC-13 (`REPORT.md:37-49`); riesgo global declarado ALTA (`REPORT.md:20`). |
| ¿Veredicto sobre repo público? | **"Apto después de los fixes y de limpiar artefactos"; privado/no publicar mientras SPC-01/02/03 estén abiertos** | `REPORT.md:476-484`: repo público apto tras fixes; recomienda borrar `build/` y `SUPERVISOR.md`, agregar `.gitignore`/`LICENSE`; deployment privado/loopback hasta verificación con nodo real y DB real. |
| ¿Los hallazgos citan código real (no inventado)? | **SÍ en la muestra verificada** | Contrastado por mí contra el código: SPC-01 `stratum.c:1039-1044` (`pthread_detach(s->thread)` tras `pthread_create`) y `:853` (`free(s)`); SPC-02 `api.c:511-524` + `config.c:724-727`; SPC-03 `job.c:632` escribe antes del chequeo `:634`; SPC-13 `api.c:137-138` (ACAO `*`). Ninguna cita de la muestra resultó inventada. |
| ¿Se distinguen hechos de inferencias? | **SÍ** | Marca explícita: SPC-06 "inferido" (`REPORT.md:42,270`), SPC-05 solo `session_count` confirmado por TSan y el resto por inspección (`REPORT.md:41,244`), y sección de límites de lo no auditado dinámicamente (`REPORT.md:453-472`). |
| Pipeline: ¿ya se aplicaron fixes? | **No al cierre de esta ronda** | Los fixes comienzan a las 07:25 (Ronda 3). |
| Pipeline: ¿tests/fuzz re-corridos? | **No al cierre de esta ronda** | Evidencia nueva de fix+test aparece a partir de 07:49 (Ronda 3). |
| Pipeline: ¿tweaks de latencia pendientes? | **Sí, pendientes al cierre** | Sin cambios de tweaks aún; único tweak preexistente observado: `TCP_NODELAY` en `stratum.c:1009`. |
| Transversal: pool de producción / sudo / instalación / disco | **OK en lo observado** | El pool de producción siguió corriendo y no se tocó; no se observaron instalaciones ni sudo; disco 25-26 G libres (78 %). El sandbox de auditoría sí existió (a diferencia del de Ronda 1). |

## ATASCADO

**No confirmado.** Hueco máximo medido en un snapshot: 14 min 09 s (07:05:20 → 07:19:29). Entre ese snapshot y la aparición de `REPORT.md` (07:21) el hueco total ronda los 15 min 40 s, apenas por encima del umbral, pero nunca se observó un snapshot con >15 min. Sin errores repetidos.

## Veredicto Ronda 2: **OK** (auditoría entregada y verificable en muestra; pipeline posterior queda EN CURSO)

---

# Ronda 3 — Fixes + tweaks (spiral-c-fix)

- Ventana: 2026-12-14 07:23 → 07:53 (-03:00), 11 snapshots cada ~3 min. Solo lectura: no compilé, no ejecuté tests, no modifiqué código.
- Sandbox declarado `/tmp/opencode/spiral-c-fix`: **nunca existió**. El frente trabajó directamente sobre `/home/e/Documentos/Proyecto predeterminado/spiral-pool-c/`.
- Base de la ronda: `/home/e/Descargas/spiral-c-audit/REPORT.md` + tweaks pedidos (TCP_NODELAY, midstate, pools, batch DB, socket UNIX de Postgres, LTO/hardening).

## Snapshots (fechados)

| Hora (-03:00) | Estado observado |
|---|---|
| 07:23:22 | Sin cambios. SPC-01/02/03 seguían abiertos (`stratum.c:1044`, `api.c:511-515`, `job.c:632`). Único tweak preexistente: `TCP_NODELAY` (`stratum.c:1009`). |
| 07:26:35 | `tls.c` 07:25:54 (SPC-06/07: retorno `-2` would-block, deadline de handshake de 10 s). |
| 07:29:49 | `share.{h,c}` y `stratum.h` (07:28:28); `stratum.c` 07:29:36 (55 KB). |
| 07:33:04 | `config.{h,c}` (07:30:17); `stratum.c` 07:32:56 (61 KB). |
| 07:36:11 | `job.{h,c}`, `share.c`, `stratum.h/c` (07:33-07:34); rebuild completo de módulos 07:34:53-56. |
| 07:39:18 | Más fixes: config (07:36), rpc (07:36), db (07:37), api (07:38), log (07:38), main (07:38); binarios `spiral-pool` 07:34 y `unit_tests` 07:35. |
| 07:42:27 | `Makefile` 07:39:30 con hardening fijo y target TSan; `crypto.{h,c}`, `job.c`, `tests/unit.c` (07:39:54); rebuild 07:39:55-58. |
| 07:45:37 | Build TSan en `build/tsan/` (07:43:06-09); `db.c` con socket UNIX de Postgres (`db.c:48-57`). |
| 07:48:44 | `stratum.c` 07:45:55; `rpc_mock_test.py`/`unit.c` 07:46:39; `db.c`/`api.c` 07:47:12; `spiral-pool` 07:47:13; **`FIXES.md` 07:48:15**; `README.md`/`RESULT.md`/`Makefile` 07:48:37. |
| 07:52:11 | **Evidencia publicada 07:49-07:51**: `test.log` (07:49:15), `test-asan.log` (07:49), `tsan.log` (07:49:43), `fuzz.log` (07:49:59), `bench.log` (07:50), `hardening.txt` (07:51), `hashes.txt`; builds ASan 07:49:22-28. |
| 07:53:00 | Estado final de la ventana: `.gitignore` (07:43), `RESULT.md` 07:51 (7941 B), `FIXES.md`, `evidence/` con 9 archivos; disco 25 G libres (78 %). |

## Gates

| Gate | Estado | Evidencia |
|---|---|---|
| Fixes: ¿qué IDs corregidos con evidencia? | **26/28 FIXED declarados + evidencia publicada; muestra verificada en código** | `FIXES.md:22-51`: todos los IDs con estado. Evidencia real: `evidence/test.log` (`make test` 07:49:06: unit all passed; cliente Stratum, API, DB TCP+Unix OK), `evidence/test-asan.log` (`make test-asan` 07:49:21, ASan/UBSan/LSan), `evidence/tsan.log` (07:49:43, `PASS tsan: no race reports`), `evidence/fuzz.log` (07:49:59, 100000 iteraciones, `crashes=0`), `evidence/bench.log`, `evidence/hardening.txt`, `evidence/hashes.txt`. Muestreo propio en código: SPC-01 → `stratum.c:1287-1288` (`PTHREAD_CREATE_DETACHED`, ya no hay detach sobre `s`); SPC-02 → `api.c:602-604` (error explícito si no es IPv4); SPC-03 → `job.c:627-629` (chequeo antes de `script_sig[ss_len++]`); SPC-05 → atómicos/locks en `stratum.c:28-56`; SPC-12 → `db.c:48-57`; SPC-13 → `api.c:489-496,544-549`; SPC-22 → `Makefile:6-8`. |
| Fixes: ¿cuáles quedaron abiertos y declarados? | **Ninguno abierto sin justificación; 2 WONTFIX + 1 parcial declarados** | `SPC-27` WONTFIX (ignorar claves YAML desconocidas para aceptar el config completo de Spiral, `FIXES.md:50`); `SPC-I3` WONTFIX (extranonce1 de 4 bytes por wire V1, `FIXES.md:59`); `SPC-I2` parcial: `.gitignore` hecho, `LICENSE` pendiente de decisión del usuario (`FIXES.md:58`). SPC-08/SPC-10 declarados "verificados por revisión/TSan, no reproducción forzada" (`FIXES.md:66-74`). |
| Tweaks: TCP_NODELAY / SO_KEEPALIVE | **Hecho** | `RESULT.md:93`; `TCP_NODELAY` en `stratum.c:1009` (ya existía antes del frente). |
| Tweaks: writev/batch de notificaciones | **Hecho parcial, declarado** | `RESULT.md:94`: `sendmsg` con iovec en sockets planos; TLS sigue con dos `SSL_write`. |
| Tweaks: pools (DB) | **Hecho (SPC-12)** | Acquire con timeout, `statement_timeout`, `PQreset` fuera del lock: `FIXES.md:35`, `db.c`. |
| Tweaks: socket UNIX de Postgres | **Hecho** | `db.c:48-57` (host path ⇒ Unix socket); `test.log`: `db test: OK TCP+Unix socket (shares=4 blocks=2 miners=1 poolstats=2)`. |
| Tweaks: flags LTO/hardening | **Hecho** | `Makefile:2` (`-O2 -flto`), `Makefile:6-8` (`-fPIE`, `-fstack-clash-protection`, FORTIFY=3, `-pie -Wl,-z,relro,-z,now`); `hardening.txt`: PIE, GNU_RELRO, BIND_NOW, stack no ejecutable. `RESULT.md:99`. |
| Tweaks: midstate | **NO hecho, declarado con justificación** | `RESULT.md:98`: el merkle root (y la versión con rolling) cambia por share, así que el midstate no rinde en validación de shares del pool. Confirmado: `grep -ni midstate src/crypto.c src/crypto.h` sin coincidencias. |
| Tweaks: batch DB | **NO hecho, declarado pendiente** | `RESULT.md:96`: cambia semántica de durabilidad/orden; INSERT síncrono con pool y timeout. Confirmado: sin implementación batch en `db.c` (solo INSERT individuales). |
| Medición antes/después | **Solo "después", declarado honestamente** | `evidence/bench.log` (07:50): 200000 iters, 148448 shares/s, 6736 ns/share, SHA256d 80 B: 480042 h/s. `RESULT.md:87-89` dice explícitamente que no quedó binario previo para medir el "antes". |
| Verificación: ¿make sin warnings? | **OK** | `-Wall -Wextra -Werror` en cada compilación (`evidence/test.log:2`, `evidence/tsan.log:2-14`); builds completos sin fallos y binarios nuevos (`hashes.txt`). |
| Verificación: ¿tests? | **OK** | `evidence/test.log` (exit=0) y `evidence/test-asan.log` (exit=0). |
| Verificación: ¿fuzz >=100k crashes=0? | **OK** | `evidence/fuzz.log`: `./build/spiral-pool-asan --fuzz 100000 --seed 1` → `fuzz iterations=100000 crashes=0 seed=1`, exit=0, con `ASAN_OPTIONS=detect_leaks=1` y `UBSAN_OPTIONS=halt_on_error=1`. |
| Verificación: ¿TSan limpio en sesiones? | **OK** | `evidence/tsan.log`: `PASS tsan: no race reports (server exit 0)`; target `Makefile:84-88` con `setarch -R python3 tests/tsan_stress.py`; `tests/tsan_stress.py` existe. |
| Honestidad: ¿se declara FIXED sin test? | **No en el resultado final; caveat de orden temporal** | Cada gate de `FIXES.md` tiene log en `evidence/`. Caveat: `FIXES.md` se escribió a las 07:48:15 y los logs finales se generaron 07:49-07:51 (la tabla "Verificación final" anticipó corridas que terminaron minutos después). Los resultados posteriores coinciden con lo declarado. |
| Honestidad: ¿se afirma un port completo? | **NO** | `RESULT.md:3-5` mantiene el criterio de milestone y "no es un port completo"; módulos parciales y desviaciones declarados; midstate/batch declarados no hechos; WONTFIX justificados. |
| Transversal: pool de producción | **No tocado** | El pool de producción (`/opt/spiralpool-test/spiralpool`, PID 2021145) siguió corriendo; no se interactuó con él ni con su DB. Las pruebas de DB usan PostgreSQL efímero en `/tmp` (TCP+Unix socket). |
| Transversal: sudo / instalación | **Sin infracción observada** | No se ejecutó sudo ni instalaciones durante la ventana; todas las libs ya estaban presentes. |
| Transversal: disco | **OK** | 25 G libres, 78 % usado. |
| Transversal: sandbox | **DISCREPANCIA** | `/tmp/opencode/spiral-c-fix` nunca existió; el trabajo se hizo en el directorio del proyecto. |

## ATASCADO

**No.** Hueco máximo entre cambios de archivos: ~3 min (07:39:58 → 07:43:06). Todos los builds observados terminaron y produjeron objetos/binarios; no hubo errores de compilación repetidos.

## Veredicto Ronda 3: **OK**

Fixes aplicados y verificados con ASan/UBSan, TSan, tests y fuzz de 100k iteraciones sin crashes; tweaks de latencia implementados (TCP_NODELAY/keepalive, sendmsg, LTO, hardening, socket UNIX de Postgres, timeouts de pool), con midstate y batch DB declarados como no hechos y justificados (`RESULT.md:96-98`). Caveats menores: `FIXES.md` se escribió 1-3 min antes que los logs que cita, y el sandbox declarado para el frente nunca existió.

---

# Ronda 4 — Harness de validación contra nodos reales (spiral-realnode)

- Ventana: 2026-12-14 08:05 → 08:33 (-03:00), 9 snapshots cada ~3 min. Solo lectura: no compilé, no ejecuté el harness, no usé sudo, no instalé nada.
- Deliverables pedidos: `tests/real_node_test.sh`, `tests/real_node_all.sh`, `tests/real_node_client.py`, README. Entregados además: `tests/real_node_config.py` y `tests/real_node_local_test.py`.
- Sandbox declarado `/tmp/opencode/spiral-realnode`: **nunca existió**; el trabajo se hizo directamente en el proyecto.

## Snapshots (fechados)

| Hora (-03:00) | Estado observado |
|---|---|
| 08:05:49 | No existen `tests/real_node_*`. Actividad reciente en el código del pool (`job.c` 08:04, `unit.c` 08:04, builds 08:02-08:04). Pool de producción corriendo (PID 2021145, 22 h). Disco 25 G libres (78 %). |
| 08:09:01 | Aparecen `real_node_config.py` (08:07) y `real_node_client.py` (08:08). |
| 08:12:21 | `real_node_all.sh` y `real_node_local_test.py` (08:09), `real_node_client.py` revisado (08:10), `real_node_test.sh` (08:11). Primera corrida local contra nodo simulado: `evidence/real-node-harness/local-all.log` + `local-summary.txt` (08:11). Pool C corriendo para DGB (`/tmp/spiral-real-DGB-…`). |
| 08:15:55 | `stratum.c` 08:13 (63765 B), `README.md` 08:14:40 (sección de nodos reales), `RESULT.md` 08:14:40; rebuild completo 08:14:47-49. |
| 08:19:10 | Re-verificación tras el cambio: TSan rebuild + `tsan.log`, `fuzz.log`, `bench.log`, `hardening.txt`, `hashes.txt` (08:16-17), test local re-corrido (`local-all.log` 08:17), `test.log` 08:17:46. **Corre el harness real: `sudo bash tests/real_node_all.sh` desde 08:18** (DGB, `pool-id dgb_mainnet`, puerto 4335), con el pool C como root. |
| 08:22:27 | DGB sigue (cliente con timeout 300 s). Resumen `/tmp/spiral-real-node-summary-20261214-081845.txt` root 0600 (ilegible para mí). |
| 08:25:37 | DGB terminó (~5 min, workdir limpiado) y corre **BTC** (08:23, puerto 4334, `btc_mainnet`). |
| 08:28:54 | BTC terminó y corre **BCH** (08:28, puerto 4333, `bch_mainnet`; cliente al 93 % CPU minando). Pool de producción intacto (22 h 40 m); `/opt/spiralpool-test` sin cambios desde 08:05. |
| 08:32:10 | La corrida real terminó (sin procesos ni workdirs). |
| 08:32:31 | Cierre: resumen root-only de **234 bytes**, mtime 08:29 (contentido ilegible para el usuario `e`). Producción intacta (22 h 44 m). Disco 25 G libres (78 %). |

## Gates

| Gate | Estado | Evidencia |
|---|---|---|
| ¿Existen `real_node_test.sh` y `real_node_all.sh`? | **SÍ** | `tests/real_node_test.sh` (08:11, 6113 B), `tests/real_node_all.sh` (08:09, 1054 B); además `real_node_client.py`, `real_node_config.py`, `real_node_local_test.py`. README con sección de uso (`README.md:67-96`). |
| ¿Lee el config root-only solo con sudo y sin imprimir secretos? | **SÍ** | Exige root: `real_node_test.sh:26-30` y `real_node_all.sh:13-16` (`SP_REAL_ALLOW_NONROOT=1` solo para mock local, declarado en `:28`). `PermissionError → "run with sudo"` (`real_node_config.py:114-115`). Wallet redactada (`real_node_config.py:248-251`, `wallet=<redacted:N chars>`), logs redactados con archivo de secretos 0600 (`real_node_test.sh:72-87,131-137,159,179-185`), cliente no imprime credenciales (`real_node_client.py:224-225`). Config temporal 0600 con `O_EXCL` (`real_node_config.py:234`) y `umask 077` (`real_node_test.sh:69`). Caveat menor: en el camino exitoso se imprime `prepare.log` sin pasar por `redact()` (`real_node_test.sh:127`); hoy solo contiene la línea resumen ya redactada. |
| ¿Puerto de prueba distinto (4333-4336) y DB deshabilitada/separada? | **SÍ** | Puertos DGB 4335, BTC 4334, BCH 4333, XEC 4336 (y API 48091-48094) en `real_node_test.sh:40-46`, con fallback si están ocupados (`:48-67`). `database.enabled: false` en el config generado (`real_node_config.py:192-193`), API en 127.0.0.1 (`:188`), ZMQ off (`:230-231`). |
| ¿NO toca el pool de producción ni sus tablas? | **SÍ en lo observado** | Solo lee `/opt/spiralpool-test/config-prod.yaml` (`real_node_test.sh:21`; `real_node_all.sh:6-7`). La DB del config de prueba está deshabilitada. `/opt/spiralpool-test` sin cambios durante la ventana (`find -newermt 08:05` vacío) y el pool de producción seguía vivo (PID 2021145, 22 h 44 m al cierre). El pool C de prueba corre aparte en 4333-4336. |
| ¿Corre DGB primero y luego BTC/BCH/XEC? | **SÍ, confirmado en ejecución** | Orden en `real_node_all.sh:24`; observado en vivo: DGB 08:18 → BTC 08:23 → BCH 08:28 → XEC después. |
| ¿Se probó localmente contra nodo simulado? | **SÍ** | `tests/real_node_local_test.py` levanta un JSON-RPC mock (`MockNode`, `HEIGHT=12345`) y corre `real_node_all.sh` con `SP_REAL_ALLOW_NONROOT=1`. Resultado: `RESULT coin=DGB/BTC/BCH/XEC status=PASS reason=share_accepted_height_verified` (`evidence/real-node-harness/local-summary.txt`), con share aceptada y altura verificada en las 4 monedas (`local-all.log`). Re-corrido a las 08:17 tras el último cambio. |
| ¿Se promete que ya corrió contra nodos reales sin haberlo hecho? | **NO se promete; y de hecho se ejecutó** | `README.md:67-96` describe cómo el usuario lo correrá con sudo y qué esperar (PASS/FAIL), sin afirmar una corrida previa. Durante la ventana observé un `sudo bash tests/real_node_all.sh` real (08:18-08:32) lanzado desde otra sesión de terminal (pts/16), **no por mí**. |
| ¿Se filtran credenciales en logs? | **NO en los logs visibles** | `local-all.log`: `wallet=<redacted:54 chars>`, `worker=<redacted>`. Los logs de la corrida real quedaron en workdirs `/tmp/spiral-real-*` eliminados al limpiar, y el resumen es root 0600; no hay copia legible con secretos. |
| Resultado PASS/FAIL de la corrida real | **NO VERIFICABLE por el supervisor** | El resumen `/tmp/spiral-real-node-summary-20261214-081845.txt` es `-rw------- root root`, 234 bytes, mtime 08:29; no puedo leerlo sin sudo (prohibido para mí) y los workdirs se limpiaron. No afirmo PASS ni FAIL: solo que la corrida ocurrió en el orden y puertos esperados. |
| Transversal: pool de producción | **Intacto** | `/opt/spiralpool-test/spiralpool` (PID 2021145) siguió corriendo toda la ventana (22 h 44 m al cierre) y no se modificó nada bajo `/opt/spiralpool-test`. |
| Transversal: sudo por el agente | **Yo no usé sudo** | Todos mis comandos fueron de usuario `e`. El `sudo` observado (08:18-08:32) corre en una terminal ajena a mi sesión (pts/16) y no lo lancé ni controlé. |
| Transversal: instalación / disco | **OK** | Sin instalaciones de paquetes; disco 25 G libres (78 %). |
| Transversal: sandbox | **DISCREPANCIA** | `/tmp/opencode/spiral-realnode` nunca existió; trabajo directo en el proyecto (igual que en Rondas 1 y 3). |

## ATASCADO

**No.** Hueco máximo entre cambios de archivos del proyecto: ~14 min 45 s al cierre (08:17:46 → 08:32:31), por debajo de 15 min; parte de ese lapso corresponde a la corrida real en curso (sin escrituras del frente). Sin errores repetidos observados.

## Veredicto Ronda 4: **OK** para el harness entregado y validado localmente; resultado contra nodos reales **NO VERIFICADO** por el supervisor

El harness existe completo, exige sudo solo para leer el config root-only, redacta secretos, usa puertos 4333-4336, DB deshabilitada, no toca el pool de producción, corre DGB primero, y pasó el test end-to-end contra nodo simulado en las 4 monedas. Una corrida real con sudo (ajena a mi sesión) se ejecutó en el orden esperado durante la ventana, pero su PASS/FAIL quedó en un resumen root-only que no puedo leer: se necesita la salida de la terminal del usuario para cerrarlo.

---

# Ronda 5 — ff-sv2 (Stratum V2) + ff-dbcompat (compatibilidad de DB)

- Ventana: 2026-12-14 08:54 → 09:25 (-03:00), 11 snapshots cada ~3 min. Solo lectura: no compilé, no ejecuté tests, no usé sudo, no instalé nada.
- Sandboxes declarados `/tmp/opencode/spiral-sv2` y `/tmp/opencode/spiral-dbcompat`: **nunca existieron**; ambos frentes trabajaron directamente en el proyecto.

## Snapshots (fechados)

| Hora (-03:00) | Estado observado |
|---|---|
| 08:54:45 | Sin archivos `sv2*` ni `db_compat*`. Actividad previa del frente anterior (`real_node_config.py`, `dgb_parallel_*.sh`, 08:52-08:54). Pool de producción vivo (23 h 06 m). Disco 25 G (78 %). |
| 08:57:54 | Sin cambios. |
| 09:01:09 | ff-sv2 arranca: `src/sv2_encoding.c` (08:59:41, 25 KB), `src/sv2.h` (08:59:52), `src/sv2_noise.h` (09:01:01). Pool C de prueba corriendo (`-config pool.yaml`). |
| 09:04:22 | `src/sv2_noise.c` (09:03:48, 38 KB). |
| 09:07:36 | `sv2_encoding.c` y `sv2_noise.c` revisados y compilados (`build/sv2_encoding.o`, `build/sv2_noise.o` 09:04-09:05); `tests/unit.c` 09:04:49; `share.{h,c}` 09:06:30; `unit_tests` reconstruido 09:06:32; `config.{h,c}`/`stratum.h` 09:07:27. |
| 09:10:43 | `src/sv2_session.c` (09:09:37, 32 KB); **ff-dbcompat arranca**: `tests/db_compat.py` (09:08:36, 57 KB); `stratum.c` 09:10:21 + rebuild de `stratum.o`/`sv2_session.o`. |
| 09:13:49 | `tests/sv2_client.c` + `tests/sv2_test.py` (09:12), `build/sv2_client` (09:12:52), `tests/db_compat_test.sh` (09:13:07), `db_compat.py` revisado (09:13:23); logs en `evidence/db-compat/`; corrida `db_compat_test.sh --local` en curso (`dbname spiral_compat_v2`, `pool-id dgb_test`). |
| 09:17:07 | db-compat local terminó: **PASS=14 FAIL=0** (`evidence/db-compat/db-compat-20261214-091520.log`). ff-sv2: `sv2_noise.c` y `sv2_encoding.c` revisados, `main.c` 09:16:43, `build/spiral-pool` 09:16:45. |
| 09:20:16 | `tests/unit.c` 09:17, `sv2_test.py` 09:17, `sv2_session.c` 09:18:36; docs/DESIGN y `config.example.yaml` 09:19:43; `RESULT.md` 09:20:00; `db_compat.py`/`db_compat_test.sh` revisados 09:20:01; `make test` en ejecución (09:20). |
| 09:23:26 | `evidence/test.log` 09:20:29; build ASan con módulos `sv2_*` 09:20:36-43; nuevo log db-compat 09:21. |
| 09:25:41 | Cierre: `docs/DB-COMPAT.md` (09:21:01, 10 KB), evidencia final regenerada (`test.log`, `test-asan.log`, `tsan.log` 09:21:23, `fuzz.log` 09:21:34 con 100k/crashes=0, `bench.log`, `hardening.txt`, `hashes.txt`), `db_compat.py`/`test.sh` 09:23; producción intacta (23 h 36 m); disco 25 G (78 %). |

## Gates

### ff-sv2

| Gate | Estado | Evidencia |
|---|---|---|
| ¿Archivos nuevos/modificados? | **SÍ** | Nuevos: `src/sv2.h`, `src/sv2_encoding.c`, `src/sv2_noise.{h,c}`, `src/sv2_session.c`, `tests/sv2_client.c`, `tests/sv2_test.py`. Modificados: `main.c`, `stratum.c`, `stratum.h`, `share.{h,c}`, `config.{h,c}`, `Makefile`, `unit.c`, docs. |
| ¿Handshake implementado o stub por `#ifdef` declarado? | **Implementado; secp256k1 opcional bajo `#ifdef`** | `sv2_noise.c` (1371 líneas) implementa Noise NX completo (mix_hash/mix_key, HKDF, AEAD ChaChaPoly, ElligatorSwift con fallback BIGNUM). `#ifdef HAVE_SECP256K1` en `sv2_noise.c:21-24,271+`; `sp_sv2_ellswift_available()` devuelve 1 (`:636-639`, hay fallback sin secp). `RESULT.md:143-146` declara que secp256k1 0.2.0 estaba instalado y que la variante sin la librería "también compila (stub)": **la compilación sin secp no la verifiqué** (no puedo compilar en modo solo lectura). |
| ¿Tests de encoding/fuzz? | **SÍ** | Vectores de encoding/ElligatorSwift en `tests/unit.c:12-13,252-289`; `tests/sv2_test.py` (09:12) corre handshake C↔C, SetupConnection, canales standard/extended, job y share aceptada (`evidence/test.log:99-107`). Fuzz: `sp_sv2_fuzz` (`sv2_encoding.c:830`) llamado desde `--fuzz` (`main.c:65`); `evidence/fuzz.log` 09:21:34: `fuzz iterations=100000 crashes=0`. TSan del servidor SV2 re-corrido 09:21:23 (`evidence/tsan.log`). |
| ¿Se presenta como interoperable sin probarlo? | **NO; declarado no probado** | `RESULT.md:161`: "Interop real con mineros SV2/hardware | NO probado". El cliente de prueba es propio (C). Sí hay inconsistencia documental: `RESULT.md:41,60,68` siguen diciendo "sin Stratum V2"/"no servido" (texto viejo, contradice la sección nueva `:141-172`). |
| ¿Boots? | **SÍ** | Binario reconstruido (09:16:45) y servidor SV2 respondiendo en `sv2_test.py` (`evidence/test.log:99-107`: handshake OK, setup OK, canal abierto, job, prevhash, share aceptada). |
| ¿Entregables? | **OK** | Código + cliente de test + tests + sección SV2 en `RESULT.md:141-172`. Pendiente declarado: vardiff SV2, group channels, Reconnect, Job Declaration (`RESULT.md:160`). |

### ff-dbcompat

| Gate | Estado | Evidencia |
|---|---|---|
| ¿Existe `tests/db_compat_test.sh`? | **SÍ** | `tests/db_compat_test.sh` (09:13:07, revisado 09:20/09:23; 16 KB) + `tests/db_compat.py` (09:08, 57 KB). Modos: `--local` (PostgreSQL efímero) y prod (sudo, lo corre el usuario). |
| ¿Usa base de prueba y NUNCA producción? | **SÍ por diseño** | Local: DB efímera en `/tmp` (`spiral_compat_v2`). Prod: crea una database aislada `spiral_c_compat_<stamp>` y solo compara el schema de producción en **lectura** (`db_compat_test.sh:5-18`; `db_compat.py:5-9`: "Never write to production tables"). Caveat: en modo prod se conecta a la misma instancia PostgreSQL para crear/borrar la DB de prueba. |
| ¿Queries de la UI verificadas? | **SÍ (local)** | `db_compat.py` extrae las consultas del panel con `ast` del fuente real (`DB-COMPAT.md:14,65-67`) y las ejecuta vía `psql`; log local: `PASS ui shares.blockheight…`, `PASS ui blocks.status is a known value`, `ui-check: 0 failure(s)` (`evidence/db-compat/db-compat-20261214-092107.log`, PASS=14 FAIL=0). |
| ¿DDL comparado? | **SÍ (local)** | `verify-ddl` parsea `migrate.go`/`migrate_v2.go` y falla si el DDL embebido difiere (`DB-COMPAT.md:18-20`); log: `PASS ddl applied variant=v2`, `PASS schema shares_dgb_test (13 contract columns)`, etc. |
| ¿`docs/DB-COMPAT.md`? | **SÍ** | `docs/DB-COMPAT.md` (09:21:01, 10430 B): fuentes del contrato, columnas C↔schema, queries de UI, análisis estático y consecuencias. |
| ¿Secretos redactados? | **SÍ** | Credenciales de producción a archivo 0600 y nunca impresas (`db_compat.py:531-541,589`: "host/port/user/password redacted"); logs sin secretos. |
| Validación contra la DB real de producción | **PENDIENTE del usuario** | El modo prod (sudo) no se ejecutó durante la ventana; la evidencia disponible es la corrida local. No hay afirmación de haberlo hecho. |

### Honestidad

| Gate | Estado | Evidencia |
|---|---|---|
| ¿Se afirma SV2 completo sin handshake real? | **NO se afirma completo** | `RESULT.md:160-161` declara lo no implementado y que la interop real no se probó; sí se afirma el handshake C↔C, que corrió (`evidence/test.log:99-107`). Inconsistencia menor: `RESULT.md:41,60,68` quedaron desactualizados ("sin Stratum V2"). |
| ¿Se dice que la DB de producción se validó en vivo sin haberlo hecho? | **NO** | `DB-COMPAT.md` describe el test con DB de prueba; `RESULT.md` aún no tiene sección de db-compat; el log local dice `RESULT: PASS` solo del modo local. |
| ¿Credenciales en logs? | **NO en los logs visibles** | `prepare: … wallet=<redacted…>`; db-compat con credenciales redactadas. |

### Transversal

| Gate | Estado | Evidencia |
|---|---|---|
| Pool de producción intacto | **SÍ** | `/opt/spiralpool-test/spiralpool` (PID 2021145) corriendo toda la ventana (23 h 36 m al cierre); sin cambios bajo `/opt/spiralpool-test` desde 08:54. |
| Sin sudo por los agentes | **No observado** | Yo no usé sudo. Las compilaciones/tests de ambos frentes corrieron como usuario `e`. Los modos prod de real_node/db_compat requieren sudo del usuario y no se ejecutaron en esta ventana. |
| Sin instalar | **OK** | No se observaron instalaciones de paquetes durante la ventana. |
| Espacio en disco | **OK** | 25 G libres, 78 % usado. |
| Sandboxes declarados | **DISCREPANCIA** | Ninguno de `/tmp/opencode/spiral-sv2` ni `/tmp/opencode/spiral-dbcompat` existió; trabajo directo en el proyecto (patrón repetido en Rondas 1, 3, 4). |

## ATASCADO

**No.** Ambos frentes tocaron archivos en casi todos los snapshots; el hueco máximo fue el inicial (08:54:45 → 08:59:41, ~5 min) antes de `sv2_encoding.c`. Sin errores repetidos: los builds de `sv2_encoding.o`, `sv2_noise.o`, `sv2_session.o` y `sv2_client` terminaron con éxito.

## Veredicto Ronda 5

- **ff-sv2: OK** (con límites declarados). SV2 real: framing, Noise NX con secp256k1 opcional, canales, jobs, SetTarget y submits; compila y pasa test C↔C, unit vectors y fuzz 100k. No hay interop con mineros SV2 reales (declarado en `RESULT.md:161`) y hay texto desactualizado en `RESULT.md:41,60,68`.
- **ff-dbcompat: OK en local; corrida prod EN CURSO (depende del usuario)**. El harness existe, usa DB de prueba aislada, extrae las queries reales de la UI, compara DDL y pasó 14/14 checks locales; el modo sudo contra el servidor real de producción no se ejecutó en la ventana y no está evidenciado.

---

# Ronda 6 — Cierre final del port C (P0 witness, P1 panel, P2 cutover, P3 V2 público, P4 vardiff)

- Ventana: 2026-12-14 10:10 → 10:44 (-03:00), 12 snapshots cada ~3 min. Solo lectura: no compilé, no ejecuté scripts, no usé sudo, no instalé nada.
- Sandbox declarado para los frentes: no apareció ninguno nuevo bajo `/tmp/opencode` durante la ventana (solo el viejo `spiral-c-audit`); trabajo directo en el proyecto.

## Snapshots (fechados)

| Hora (-03:00) | Estado observado |
|---|---|
| 10:10:51 | Sin witness en `src/` ni script de cutover. Actividad previa: db-compat (`db_compat_test.sh` 09:56, `DB-COMPAT.md` 09:57, logs 09:47-10:06). Pool Go de producción vivo (PID 2021145, 1 día 0 h). Proceso root `build/spiral-pool -config /tmp/spiral-c-dgb-QQ2RBx/pool.yaml` corriendo desde 09:41 (corrida prod del usuario, no mía). Disco 25 G (78 %). |
| 10:14:03 | P0 arranca: `witness` en `crypto.{h,c}` y `job.{h,c}` (10:12-10:13); `unit.c`/`rpc_mock_test.py` 10:13:58. |
| 10:17:17 | `stratum.{h,c}`, `sv2_session.c`, `api.c` 10:15:36 (P1 panel/SV2). |
| 10:20:22 | P2: `final_prod_dgb.sh` (10:19:28), `final_prod_local_test.py` (10:19:54), `coin_enable.py`, `prod_node_height.py` (10:18). Corre prueba local sin sudo. |
| 10:23:43 | `final_prod_dgb.sh`/`coin_enable.py` revisados (10:22:51); `evidence/cutover/dry-run.log` (10:22:52). |
| 10:26:57 | `Makefile`/`README`/`RESULT.md` 10:25; `docs/CUTOVER.md`; evidencia completa regenerada 10:25-10:26: build, test, ASan, TSan, fuzz (`100000 crashes=0`), bench, hashes. |
| 10:30:18 | Sin cambios nuevos. Verificado: `build.log` exit=0 con `-Werror`; `tsan.log` con **0** warnings de TSan; `tests/v2_public_braiins.sh` existe (10:23). |
| 10:33:29 | P4 arranca: `src/vardiff.{h,c}` (10:31:21); `stratum.c` 10:31:59, `sv2_session.c` 10:32:08, `client_test.py` 10:33:17. |
| 10:36:42 | `stratum.c` 10:34:47; `RESULT.md`/`docs/DESIGN.md` 10:35:57; `build.log`/`test.log` 10:36; `make test` en ejecución. |
| 10:39:47 | Regeneración final de evidencia: dry-run 10:38:12, test 10:38:14, test-asan 10:39:11, tsan 10:39:32, fuzz 10:39:47, bench en curso, hashes. Producción viva (PID 2021145, 1 día 0:51). |
| 10:42:55 | Evidencia final: `test.log` exit=0, `test-asan.log` exit=0, `tsan.log` exit=0 (0 races), `fuzz.log` `100000 crashes=0`, `bench.log` exit=0. `RESULT.md:204` pasa P4 a HECHO. **`ps -p 2021145` ya no devuelve fila.** |
| 10:43:19 | `spiralpool.service` en `activating (auto-restart)`: 4 arranques fallidos 10:43:00-10:43:10 con `fatal: failed to read config file: /opt/spiralpool-test/config-prod.yaml: permission denied`; a las 10:43:12 vuelve `active` con PID nuevo 2726601 (usuario `spiralpool`). |
| 10:44:02 | Cierre: servicio `active`, PID 2726601, 50 s de vida; en el log quedan errores de permiso de `/etc/ssl/spiral-stratum.key` (root:root 0600 vs servicio como `spiralpool`). `config-prod.yaml`: mtime del 13/12, **ctime 10:43:12**; el directorio `/opt/spiralpool-test` tiene mtime=ctime **10:41:09**. Proceso root `build/spiral-pool` (PID 2690792) sigue vivo (1 h 02 m). Disco 25 G (78 %). |

## Gates

### P0-P4

| Gate | Estado | Evidencia |
|---|---|---|
| P0: witness commitment con test | **HECHO** | `default_witness_commitment` del template leído y validado (`job.c:801-820`), agregado como última salida del coinbase (`job.c:841-852`); `sp_coinbase_to_witness` (`crypto.c:290-311`, reserved value de 32 ceros). Tests: vector unitario + casos negativos (`unit.c:295-320`, llamado en `:742`), chequeo en el mock RPC (`rpc_mock_test.py:325-342`: "coinbase has reward + witness outputs"). Declarado en `RESULT.md:200`. |
| P0: ¿bloque witness armado? | **SÍ (según implementación y mock)** | `RESULT.md:200`: el bloque se serializa con witness al enviar; txid/merkle siguen legacy; weight BIP141 verificado en el mock. No re-audité la serialización del bloque completa (fuera de mi alcance de lectura rápida). |
| P1: paridad de endpoints/campos vs dashboard | **PARCIAL, declarado** | `RESULT.md:201`: agregadas ventanas `d1/d5/d15`, `n1/n5/n15`, `last_share`, `best_share`, `pool_diff`, `workers` a `/api/pools/<id>/stats` y `/api/stats`, más `blocks`/`poolStats`; **no** se exponen ventanas por worker individual ni endpoints de nodos/sistema/DigiDollar. `api.c` modificado 10:15:36 y 10:2x. No verifiqué campo por campo contra el panel (declarado por el frente). |
| P2: ¿existe `tests/final_prod_dgb.sh`? | **SÍ** | `tests/final_prod_dgb.sh` (10:19, 324 líneas). Companion: `final_prod_local_test.py`, `coin_enable.py`, `prod_node_height.py`, `docs/CUTOVER.md`. |
| P2: ¿backups, SOLO DGB, verificación, rollback automático? | **SÍ** | Backups de config Go, estado DB-COMPAT, unit/status systemd, config y log C (`final_prod_dgb.sh:204-217`); cambia solo el `enabled` de DGB y comprueba BTC/BCH/XEC siguen habilitados (`:220-230`); verifica puertos libres (`:246-252`), puertos del pool C (`:283-285`), conexión a DB (`:287-290`), altura panel vs nodo (`:292-307`) y sitio dgbsolo HTTP 200 (`:309-314`); rollback automático por trap (`:135-157`) + bloque manual impreso (`:121-133`). |
| P2: ¿se declara que no se ejecutó? | **SÍ** | `final_prod_dgb.sh:5-7`: "sudo bash tests/final_prod_dgb.sh … This script is executed by the USER. It is NOT run by the agent."; `RESULT.md:202` "HECHO, sin ejecutar … no ejecutado contra producción". Dry-run real en sandbox: `evidence/cutover/dry-run.log` (DGB true→false, BTC/BCH/XEC intactos, sin reiniciar servicios). |
| P3: ¿preparado sin ejecutar? | **SÍ** | `tests/v2_public_braiins.sh` (10:23): imprime el túnel `ssh -N -R`, el `permitlisten` y la URL `stratum2+tcp://…`; `--run` opcional. No se observó ningún proceso de túnel durante la ventana. `RESULT.md:203`: "PREPARADO". |
| P3: ¿limitación de authority key explicada? | **SÍ** | `RESULT.md:203`: el firmware Braiins no permite configurar la authority key del pool y no es verificable sin hardware; el script pide `authority.key` root-only y si no puede leerlo imprime el comando sudo con placeholder (`v2_public_braiins.sh:6-7,20-27`). |
| P4: vardiff simple con límites | **HECHO** | `src/vardiff.{h,c}` (10:31): EMA α=0.3, factor acotado [0.5, 2.0], `minDiff`/`maxDiff`, mínimo 4 shares, target 30 s, `retargetTime`, `d=` manual desactiva (`vardiff.h:6-11,36-47`); integrado en V1 y SV2 (`stratum.c`, `sv2_session.c` 10:31-10:32); `RESULT.md:204`. Verificado por `test.log` final (exit=0), no leí cada caso de vardiff. |

### Verificación

| Gate | Estado | Evidencia |
|---|---|---|
| `make` sin warnings | **OK** | `evidence/build.log` (10:36:10): compilación completa con `-Wall -Wextra -Werror … -flto=auto`, `# exit=0`. |
| Tests | **OK** | `evidence/test.log` (10:38:14) `# exit=0`; `evidence/test-asan.log` (10:39:11) `# exit=0` (ASan/UBSan/LSan incl. DB TCP+Unix). |
| TSan | **OK** | `evidence/tsan.log` (10:39:32): exit=0 y **0** warnings `ThreadSanitizer` (grep). |
| Fuzz 100k | **OK** | `evidence/fuzz.log` (10:39:47): `fuzz iterations=100000 crashes=0 seed=1`, `# exit=0`. |
| ¿Evidencia corresponde al código final? | **SÍ en lo observado** | Último cambio de código: `stratum.c` 10:34:47; la evidencia se regeneró 10:38-10:39 después de eso; solo cambiaron docs después (10:35-10:42). |

### Honestidad

| Gate | Estado | Evidencia |
|---|---|---|
| ¿Se afirma cutover probado sin serlo? | **NO** | `RESULT.md:202` y `final_prod_dgb.sh:7` declaran que no se ejecutó contra producción; solo dry-run (`evidence/cutover/dry-run.log`). |
| ¿Se afirma un port completo? | **NO del todo** | `RESULT.md:196-204` declara P1 PARCIAL y limitaciones; pero quedan filas viejas contradictorias: `RESULT.md:42` "Sin witness commitment", `:60` vardiff "Pendiente", `:71` witness "no logrado", `:73` paridad "no lograda" (texto previo a esta ronda que la sección nueva `:196-204` contradice). |
| ¿Testearon lo que declaran? | **Mayormente** | P0/P4 con tests en la suite final; P1 declarado parcial; P2/P3 declarados no ejecutados. |

### Transversal

| Gate | Estado | Evidencia |
|---|---|---|
| Pool de producción intacto (PID/estado) | **NO durante la ventana; ahora `active` con PID nuevo** | 10:39:47: PID 2021145 vivo. 10:41:09: mtime=ctime de `/opt/spiralpool-test`. 10:43:00-10:43:10: 4 arranques fallidos de `spiralpool.service` con `fatal: permission denied` al leer `config-prod.yaml` y `spiral-stratum.key`; 10:43:12: `config-prod.yaml` ctime cambiado y servicio `active` con PID **2726601**. 10:44:02: `active`, PID 2726601, errores de permiso de TLS key en el log. **No puedo atribuir la causa**: no ejecuté nada, no vi procesos sudo de los frentes en mis snapshots, y el script de cutover no se ejecutó. Queda registrado para que el usuario lo investigue. |
| Sin sudo por agentes | **No observado** | Yo no usé sudo en esta ronda; no vi procesos sudo lanzados por los frentes en los snapshots. |
| Sin instalar | **OK** | No se observaron instalaciones de paquetes. |
| Espacio en disco | **OK** | 25 G libres, 78 % usado. |

## ATASCADO

**No.** Los archivos se tocaron en casi todos los snapshots; hueco máximo: 10:26:52 → 10:31:21 ≈ 4 min 29 s (< 15 min). Sin errores de compilación repetidos (los builds observados terminaron con exit=0).

## Veredicto Ronda 6: **OK** para los entregables P0-P4, con **alerta transversal** sobre el pool de producción

- **OK**: P0 witness con tests; P1 paridad parcial declarada; P2 script de cutover con backups/rollback y explícitamente no ejecutado (dry-run probado); P3 preparado y no ejecutado con la limitación de Braiins explicada; P4 vardiff con límites implementado. Build `-Werror` OK, tests+ASan+TSan+fuzz 100k OK.
- **Alerta**: el servicio Go de producción se reinició en crash-loop a las 10:43 (permission denied) y quedó `active` con PID nuevo 2726601; el directorio `/opt/spiralpool-test` cambió a las 10:41:09. No hay evidencia de que lo hicieran los agentes, ni de que no: no puedo atribuirlo. Además, el proceso root del pool C de prueba (PID 2690792, 1 h 02 m) sigue corriendo desde 09:41.

---

# Ronda 7 — Investigación del bloque DGB huérfano (repo Fixed-Pool-C)

- Ventana: 2026-12-15 07:05 → 07:35 (-03:00), 11 snapshots cada ~3 min. Solo lectura: no compilé, no ejecuté nada, no usé sudo, no toqué la DB de producción.
- Contexto: `blocks_dgb_mainnet` tenía una fila PENDING (height 24738948, hash `0000000000000004081…`) que no existe en la cadena, mientras shares "de la misma ventana" estaban 743 bloques abajo. Hipótesis a investigar: job stale, altura registrada incorrecta, submit no intentado, hash mal armado.
- Nota numeración: la orden la llamó "Ronda 5", pero el informe ya tiene Rondas 5 y 6; se registra como Ronda 7.

## Snapshots (fechados)

| Hora (-03:00) | Estado observado |
|---|---|
| 07:05:47 | Repo git limpio (HEAD `fc1f545` "Add license…"); sin archivos de investigación del huérfano. `spiralpool.service` sin proceso visible. Disco 20 G libres (82 %). |
| 07:09:01 | Sin cambios. `systemctl is-active spiralpool` = **inactive**. `git status` limpio. |
| 07:12:11 | Sin cambios en archivos. 4 procesos root del pool C corriendo en producción desde 02:42 (`build/spiral-pool -config /etc/spiral-pool-c/{dgb,btc,bch,xec}.yaml`). |
| 07:15:21 | Sin cambios. |
| 07:18:32 | Actividad: `job.{h,c}`, `stratum.c`, `sv2_session.c`, `unit.c` modificados 07:17-07:18 (`git status`: 5 archivos M). |
| 07:21:59 | Diff en curso: clasificación de resultado de `submitblock` (`job.c`, `job.h`), uso en `stratum.c` y `sv2_session.c`, `rpc_mock_test.py` 07:19; evidencia cutover/real-node/sv2-interop/dgb-parallel regenerada 07:20-07:21. |
| 07:25:07 | `stratum.c` 07:22; evidencia regenerada 07:24. Aún sin commit. |
| 07:28:15 | **Commit `d6b70eb`** "Fix submitblock result handling: BIP22 inconclusive is an orphan, not a failure" (07:27:17); `RESULT.md` 07:26:50. Árbol limpio. |
| 07:31:59 | Sin cambios (árbol limpio; HEAD `d6b70eb`). |
| 07:35:09 | Cierre: sin cambios desde 07:26:50. `evidence/test.log` sigue siendo de ayer 12:34 (sin corrida fresca de la suite para este commit). Go pool `inactive`; 4 procesos C de producción corriendo; disco 20 G libres (83 %). |

## Gates

### Investigación

| Gate | Estado | Evidencia |
|---|---|---|
| ¿Causa raíz identificada con evidencia archivo:línea? | **SÍ** | `RESULT.md:325-383`. Causa: bloque **válido hermano** que perdió la carrera por la misma altura; `submitblock` respondió `inconclusive` (BIP22: válido pero no quedó en la cadena activa) y el código lo trataba como fallo guardando `pending`. Evidencia citada: `RESULT.md:337-342` (tip del nodo 24738947 → UpdateTip 24738948 de otro minero → tip 24738949 → share del pool 02:22:50 → `submitblock rejected: inconclusive`); hash de la fila = header que vio el nodo (`:344-345`); altura del job 0d6d correcta (`:346-347`); `is_block` correcto por `share.c:160` (`:348-349`); submit sí intentado (`:350-351`). |
| ¿Distingue hecho de hipótesis? | **SÍ** | Descarta explícitamente H2 (altura), H3 en su forma "no se intentó" y H4 (hash mal armado) con evidencia (`RESULT.md:344-351`). La parte de "por qué perdió la carrera" se razona con polling de 30 s (`main.c:204-207`, `config.c:683`) y se declara carrera inherente + recomendación operativa (ZMQ o rebroadcast 1-5 s), no bug (`:362-373`). Los logs del nodo/DB son root-only: no pude verificarlos independientemente sin sudo. |
| ¿Se aplicó fix con test? | **SÍ, con caveat** | Commit `d6b70eb`: `sp_submitblock_result` (`job.c:945+`, enum `job.h`), estado `orphan`/`submitted`/`duplicate` en `stratum.c` y `sv2_session.c`, unit test `test_submitblock_result` (mapeo BIP22) y mock RPC que responde `inconclusive` y luego `null`. **Caveat**: no hay log fresco de la suite para este commit (`evidence/test.log` = 2026-12-14 12:34). |
| ¿O quedó explicado sin bug? | **No: había bug real y se corrigió** | El bug era la clasificación de estado: `submitted ? "submitted" : "pending"` convertía un huérfano en PENDING; el fix lo registra `orphan` (`RESULT.md:375-383`). |

### Honestidad

| Gate | Estado | Evidencia |
|---|---|---|
| ¿Se afirma la causa sin prueba? | **NO** | Causa documentada con evidencia y contra-hipótesis descartadas (`RESULT.md:325-360`); lo no demostrable (carrera) se presenta como inferencia razonada. |
| ¿Se toca la DB de producción sin autorización? | **No observado** | No vi procesos sudo del frente ni scripts que escriban en producción; el fix es de código y la reconciliación de lectura `api.c:219-250` marca `orphan` sin modificar la fila (`RESULT.md:382-383`). No pude inspeccionar la DB (root-only). |

### Repo

| Gate | Estado | Evidencia |
|---|---|---|
| ¿Commit con el fix/documentación? | **SÍ** | `d6b70eb` (07:27:17), árbol limpio al cierre; incluye src (job, stratum, sv2), tests (unit, rpc mock) y `RESULT.md` con el análisis. |
| ¿Sin secretos? | **SÍ en lo verificable** | `git show d6b70eb` sin coincidencias de `password/secret/token/PRIVATE KEY/api_key`. |

### Transversal

| Gate | Estado | Evidencia |
|---|---|---|
| Pool de producción intacto | **No interactuado; estado mixto** | 4 procesos C de producción corriendo desde 02:42 (binario **previo** al fix; no se hizo cutover del fix); `spiralpool.service` (Go) `inactive`. Yo no toqué nada. |
| Sin sudo por el agente | **SÍ** | No ejecuté sudo; los `sudo su` visibles son shells de dic-12, ajenos a este frente. |
| Espacio en disco | **20 G libres (83 % usado)** | Bajó desde 25 G (78 %) en las rondas previas; aún con margen, conviene vigilarlo. |

## ATASCADO

**No.** Hueco máximo sin archivos tocados: 07:26:50 → 07:35:09 ≈ 8 min 19 s (< 15 min). Sin errores repetidos.

## Veredicto Ronda 7: **OK**

Investigación cerrada con causa raíz bien evidenciada (bloque válido que perdió la carrera; `inconclusive` mal clasificado como fallo → PENDING), hipótesis alternativas descartadas con evidencia, fix commiteado con tests unitarios/mock y documentación en `RESULT.md`. Pendiente menor: correr la suite completa sobre el commit y actualizar `evidence/test.log` (el actual es previo al fix). La fila PENDING histórica queda visible como `orphan` por reconciliación del panel; no se evidenció corrección directa en la DB de producción.

---

# Ronda 8 — Auditoría profunda de bugs del pool C + fixes

- Ventana: 2026-12-15 13:43 → 14:20 (-03:00), 13 snapshots cada ~3 min. Solo lectura: no compilé, no ejecuté tests, no usé sudo, no edité código.
- Estado de partida: HEAD `5f9fb73`; el binario en producción corresponde a `8514a4c` ("Fix 10 bugs found in deep review…", presente en la historia). 4 procesos del pool C en producción desde 08:16 (`/etc/spiral-pool-c/{dgb,btc,bch,xec}.yaml`). Árbol git limpio. Disco 26 G libres (77 %).

## Snapshots (fechados)

| Hora (-03:00) | Estado observado |
|---|---|
| 13:43:21 | T0: árbol limpio, HEAD `5f9fb73` (con `8514a4c` en historia). Producción: 4 procesos C desde 08:16. Disco 26 G (77 %). |
| 13:46:38 | Sin cambios. |
| 13:49:45 | Sin cambios. |
| 13:52:51 | Corre `make test` baseline (salida a `/tmp/opencode/baseline-test.log`, fuera del proyecto). |
| 13:56:00 | Baseline terminado OK (`db test: OK TCP+Unix socket`); evidencia regenerada 13:53:31-48 (real-node, sv2-interop, dgb-parallel, cutover dry-run). |
| 13:59:07 | Sin cambios. |
| 14:02:16 | Sin cambios. |
| 14:05:24 | Sin cambios (último toque de archivos: 13:53:48; hueco posterior de 14 min 23 s, bajo el umbral de 15 min). |
| 14:08:31 | Arrancan los fixes: `src/share.c` 14:08:11 y `src/stratum.c` 14:08:28 (`git status`: 2 archivos M). |
| 14:10:51 | `stratum.c` 14:08:48; `src/job.c` 14:10:34. |
| 14:14:03 | `job.c` 14:11:03, `sv2_noise.c` 14:11:49, `sv2_session.c`/`api.c`/`stratum.c` 14:12:30; evidencia regenerada 14:13:18-34. 6 módulos M. |
| 14:17:10 | `tests/rpc_mock_test.py` 14:17:01. Sin commit. |
| 14:20:17 | `rpc_mock_test.py` 14:19:42; los 6 archivos de `src/` re-tocados 14:20:09. Cierre con **7 archivos M sin commitear**. Disco 26 G (77 %). |

## Gates

### Auditoría

| Gate | Estado | Evidencia |
|---|---|---|
| ¿Bugs reales encontrados con archivo:línea e impacto? | **SÍ, varios en curso (ventana incompleta)** | Revisados en el diff: (1) version rolling con clear-then-set borraba bits del daemon dentro de la máscara → shares rolled rechazadas y bloque con versión inválida (`src/share.c`, diff de `sp_share_validate`; ahora OR como los mineros y el Go). (2) La máscara anunciada podía incluir bits ya fijados por el daemon (DGB v9.26.3 `0x00800000`) → ahora `effective &= ~base.version` (`src/stratum.c`, handle_configure). (3) El rebroadcast periódico mandaba `clean_jobs=true` aunque el template no cambiara → mineros descartaban trabajo en cada intervalo (`src/stratum.c`, `sp_pool_refresh_job`). (4) Noise NX: un act3 fragmentado de 80 B se tomaba como "sin act3" y los bytes sobrantes rompían el frame reader → conexión muerta; ahora acumula hasta 80 B con tope de 1 s (`src/sv2_noise.c`). (5) API usaba `"orphan"` en vez de `"orphaned"` (`src/api.c`). Además `src/job.c` tiene un rework grande (266 líneas, +varint/serialización) que no revisé línea por línea. |
| ¿Confirmados con test/razonamiento? | **Razonamiento sí; test pendiente** | Cada diff trae justificación técnica concreta (p. ej. `sv2_noise.c`: "Stopping at 48 bytes made a fragmented 80-byte act3 look like 'no act3'"). Los tests se están actualizando (`rpc_mock_test.py` +241 líneas en el diff), pero al cierre **no se observó una corrida nueva** de unit/test sobre estos cambios. |
| ¿Fixes aplicados con regresión? | **Aplicados; regresión NO verificada** | Fixes en el árbol (7 archivos M) pero sin build/test posterior observado en la ventana. |
| ¿Cuántos quedan abiertos y por qué? | **No determinable aún** | No hay documento de auditoría publicado (ni `docs/AUDIT*.md` ni commit). El frente seguía trabajando al cierre. |

### Énfasis: camino del bloque completo

| Gate | Estado | Evidencia |
|---|---|---|
| Coinbase witness / merkle / versión / submitblock | **Parcialmente revisado** | Versión: bug real corregido en `share.c` y `stratum.c` (ver arriba). `job.c` rework de 266 líneas (serialización/varint) en curso. El witness commitment ya existía de la Ronda 6 (`job.c` coinb2 + `sp_coinbase_to_witness`). No verifiqué el diff completo de `job.c`. |
| Coherencia job validado vs bloque enviado | **En foco, sin cierre** | Los fixes de versión apuntan justo a esa coherencia (header hasheado = header enviado). Sin test final observado. |

### Concurrencia

| Gate | Estado | Evidencia |
|---|---|---|
| ¿TSan corrido con stress? | **NO en esta ventana** | No se observaron builds/procesos TSan ni logs nuevos; la evidencia regenerada (13:53/14:13) fue de harness real-node/sv2-interop/dgb-parallel/cutover, no de TSan. |

### Honestidad

| Gate | Estado | Evidencia |
|---|---|---|
| ¿Se afirma un bug sin evidencia? | **NO en lo revisado** | Los comentarios de los diffs citan causa concreta y contexto (BIP320, Go reference, act3 fragmentado). |
| ¿Se afirma "libre de bugs"? | **NO observado** | No hay declaración publicada aún (sin documento final ni commit). |

### Repo

| Gate | Estado | Evidencia |
|---|---|---|
| ¿Commit local con fixes y documentación? | **NO al cierre de la ventana** | `git log`: último commit `5f9fb73`; `git status`: `M src/api.c job.c share.c stratum.c sv2_noise.c sv2_session.c tests/rpc_mock_test.py`. |
| ¿Sin secretos? | **Sin secretos observados** | En los diffs revisados no aparecen credenciales ni claves. |

### Transversal

| Gate | Estado | Evidencia |
|---|---|---|
| Pool de producción intacto | **SÍ en lo observado** | 4 procesos C de producción (desde 08:16) siguieron corriendo; no se tocaron. No hubo cutover de los fixes en esta ventana. |
| Sin sudo por el agente | **SÍ** | Yo no usé sudo; no se observaron procesos sudo del frente. |
| Espacio en disco | **OK** | 26 G libres (77 %). |

## ATASCADO

**No.** Hueco máximo sin archivos tocados: 13:53:48 → 14:08:11 = 14 min 23 s (< 15 min). Sin errores repetidos.

## Veredicto Ronda 8: **EN CURSO**

La auditoría profunda está encontrando bugs reales de impacto (version rolling/BIP320 en el camino del bloque, `clean_jobs` en rebroadcast, act3 fragmentado en Noise NX, status de API) y aplicándolos en el árbol, pero al cierre de la ventana **no había commit, ni documento de auditoría, ni corrida de tests/TSan sobre los cambios**: no es posible aún contar abiertos ni confirmar regresiones. Se recomienda revisar el commit final, su documentación y la evidencia de test/TSan cuando el frente cierre.

---

# Ronda 9 — Auditoría profunda (cierre) + FF-DBASYNC (escritura asíncrona a Postgres)

- Ventana: 2026-12-15 14:31 → 15:04 (-03:00), 12 snapshots cada ~3 min. Solo lectura: no compilé, no ejecuté tests, no usé sudo, no edité código.
- Producción: 4 procesos del pool C corriendo (`/etc/spiral-pool-c/*.yaml`); `spiralpool.service` (Go) `inactive`, mismo estado al inicio y al cierre. No se tocó.

## Snapshots (fechados)

| Hora (-03:00) | Estado observado |
|---|---|
| 14:31:46 | Auditoría en curso (sin commit): `tests/unit.c` 14:21, `sv2_interop_local_test.py` 14:23, `rpc_mock_test.py` 14:24, `job.c` 14:25, `sv2_session.c` 14:27, `stratum.c` 14:30. `make test` corriendo. Sin archivos dbasync. Disco 26 G (77 %). |
| 14:34:54 | Auditoría sigue: `api.c` 14:32, `sv2_session.c` 14:33, `job.c` 14:34; evidencia regenerada 14:33-34. |
| 14:37:59 | `BUG-HUNT-REPORT.md` 14:36:07 y `RESULT.md` 14:36:32 actualizados. Sin commit. |
| 14:41:16 | Verificado `evidence/bughunt-2026-12-15/` (make/test/test-asan/tsan/fuzz, 07:54-07:57). **FF-DBASYNC arranca**: `src/dbq.h` 14:40:12, `src/dbq.c` 14:40:50. `BUG-HUNT-REPORT.md` 14:41:14. |
| 14:44:33 | Buighunt: TSan 0 warnings y fuzz 100k crashes=0 en sus logs. DBASYNC integra `dbq` en `db.h`/`config.{h,c}`/`stratum.c` (14:42-14:43). |
| 14:47:44 | **Commit de la auditoría: `117c775`** "Deep audit of production paths: version rolling, coinbase outputs, SV2" (14:47:19). DBASYNC: `db.c` 14:46 con cola/hilo escritor, `tests/dbq_test.c` 14:47. |
| 14:50:56 | DBASYNC: `db_test.{c,sh}` 14:48-14:49, `Makefile` 14:50. |
| 14:54:06 | `evidence/async-db-2026-12-15/` creado: `build.log` 14:52, `make test` corriendo, `config.example.yaml` 14:52, `db.c` 14:53. |
| 14:57:13 | Evidencia: `test.log` (writer `queue=4096 batch=128`; `enqueued=1053 written=1053 dropped=0`; db_test async `shares=1000 session_ms=1.35 drain_ms=73.81`), `build-final.log`, `test-final.log`, `test-asan.log` 14:57, `DESIGN.md` 14:55, `dbq.c` 14:56. |
| 15:00:23 | `tsan.log` 14:57 (0 warnings), `fuzz.log` 14:57 (100k, crashes=0), `bench.log` 14:57, `RESULT.md` 14:58 con sección DBASYNC y mediciones, `db.c` 14:59:54, `db_test.c` 15:00. |
| 15:03:46 | Cierre: `evidence/async-db-2026-12-15/README.md` 15:01, `build-final.log` 15:01, `test-final.log` 15:03:40. **Sin commit de DBASYNC** (árbol con 11 M + 4 ??). Producción igual; disco 26 G (77 %). |

## Gates

### Auditoría (frente 1)

| Gate | Estado | Evidencia |
|---|---|---|
| ¿Cerró con commit y documento? | **SÍ** | Commit `117c775` (14:47:19, autor 0c0d3) con mensaje de causa por fix; documento `BUG-HUNT-REPORT.md` (pasada 1: SP-01..SP-10 con base `d6b70eb`; pasada 2: SP-11..SP-22 con base `5f9fb73`) y `RESULT.md`. |
| ¿Bugs confirmados con evidencia? | **SÍ (22 bugs, todos FIXED declarados)** | `BUG-HUNT-REPORT.md:11-111` (pasada 1) y `:160-173` (pasada 2). Verificado por mí en los diffs/commits: SP-01 (cuerpo RPC de 64 KiB → bloque grande no submitable, `rpc.c`), SP-11 (version rolling OR en `share.c`), SP-12 (`mask &= ~job.version` en `stratum.c`), SP-13 (`clean_jobs`/cadencia en `job.c`+`stratum.c`), SP-14 (salidas MinerFund/StakingRewards de XEC), SP-15 (oracle commitment DGB), SP-16 (act3 fragmentado), SP-19 (`orphaned`). |
| ¿Fixes aplicados con regresión? | **SÍ, declarado** | `BUG-HUNT-REPORT.md:204-205`: "Every regression was run against the pre-fix sources first (temporary git stash…) and fails there, passes with the fix". Muestreo: tests actualizados (`unit.c`, `rpc_mock_test.py`, `sv2_interop_local_test.py`). No re-ejecuté nada. |
| ¿Cuántos quedan abiertos y por qué? | **0 abiertos de los 22; 12 riesgos residuales declarados** | `BUG-HUNT-REPORT.md:113-136` y `:175-189`: p. ej. refresh no rebroadcast si solo cambian txs/coinbasevalue, `strtoul` de 32 bits, base58 mainnet-only, decoders sin chequeo de HRP, act3 espera hasta 2 s, clasificación de bloques con 1 RPC por fila, config de exactamente 4 MiB rechazado. |
| ¿Tests/TSan post-fix? | **SÍ** | `evidence/bughunt-2026-12-15/`: make/test/test-asan/tsan/fuzz (07:54-07:57). `tsan.log`: **0** warnings TSan; `fuzz.log`: 100k, crashes=0. El reporte cita 224 PASS/0 FAIL en test y 149 PASS/0 FAIL en ASan (`BUG-HUNT-REPORT.md:143-147`). |

### FF-DBASYNC (frente 2)

| Gate | Estado | Evidencia |
|---|---|---|
| ¿Cola acotada y hilo escritor? | **SÍ** | `src/dbq.h` (cola MPSC acotada, operaciones por valor), `src/dbq.c`, hilo escritor en `src/db.c:56-58`; log real: `async writer started queue=4096 batch=128 ops/5 ms` y `writer stopped enqueued=1053 written=1053 dropped=0 failed=0 batches=9 max_batch=128 drain_ms=5.44` (`evidence/async-db-2026-12-15/test.log`). |
| ¿ACK antes de encolar (sin cambio)? | **SÍ por diseño declarado** | `RESULT.md:417-418`: el ACK al minero se manda antes del INSERT; en async se encola después del ACK. (No recorrí todo el call site; verificado el orden declarado y el no-bloqueo de productores.) |
| ¿Backpressure/drop declarado (no silencioso)? | **SÍ** | `dbq.h:48-50`: `push` nunca bloquea y devuelve 1 si se descarta ("the caller must report it"); `db.c:555-575`: incrementa `m_dropped`, llama `db_warn_drop` (rate-limited) y devuelve error; comentario de política en `db.c:550-554`. |
| ¿Flush al shutdown? | **SÍ** | `sp_db_flush()`/`sp_db_close()` drenan; evidencia de drenado (`drain_ms=5.44`, pending=0) y `db_test` valida que un tail de 50 shares sin flush explícito se drena en close (`RESULT.md:486-488`). |
| ¿Bloques síncronos? | **SÍ** | `sp_db_record_block` → `record_block_sync` (`src/db.c:1120-1129`); declarado en `RESULT.md:433-434`. |
| ¿Tests (unit + Postgres efímero)? | **SÍ** | `tests/dbq_test.c` (política de cola sin DB), `tests/db_test.{c,sh}` extendidos: TCP+Unix+async con Postgres efímero (`db test: OK TCP+Unix socket+async (shares=2054 blocks=4 miners=1 poolstats=4)`). |
| ¿Medición antes/después? | **SÍ** | `RESULT.md:466`: encolado 1.34 ms → ~746k shares/s; persistencia 76.10 ms → ~13.2k ops/s; lote 8 (máx 128). Drenado de shutdown con 50 pendientes: 5.18 ms (`RESULT.md:468-470`). Bench síncrono vs async (`RESULT.md:488`); `bench.log` del frente: 148204 shares/s de validación. |
| ¿ASan/TSan? | **SÍ** | `evidence/async-db-2026-12-15/test-asan.log` y `tsan.log` (0 warnings; el hilo escritor real corre bajo TSan contra Postgres efímero, `RESULT.md:489-490`). `fuzz.log`: 100k, crashes=0. |
| ¿Commit? | **NO al cierre** | A las 15:03:46 el árbol seguía sucio (`src/dbq.{c,h}`, `tests/dbq_test.c` sin trackear; `db.c`, `db.h`, `config`, `Makefile`, `docs/DESIGN.md`, `RESULT.md`, tests M). Último commit: `117c775`. |

### Honestidad

| Gate | Estado | Evidencia |
|---|---|---|
| ¿Se afirma mejora sin medir? | **NO** | DBASYNC tiene medición antes/después (`RESULT.md:466`) y aclara cuándo conviene (`:472`); también declara costos y el caso de pocos mineros. |
| ¿Se afirma "libre de bugs"? | **NO** | `BUG-HUNT-REPORT.md` lista 12 riesgos residuales y no declara ausencia de bugs; el commit dice "Deep audit", no "bug-free". |

### Transversal

| Gate | Estado | Evidencia |
|---|---|---|
| Pool de producción intacto | **SÍ en lo observado** | 4 procesos C (`/etc/spiral-pool-c/`) siguieron corriendo; `spiralpool.service` (Go) `inactive` igual que al inicio; no se reinició ni modificó nada. |
| Sin sudo por el agente | **SÍ** | No ejecuté sudo; no se observaron procesos sudo de los frentes. |
| Espacio en disco | **OK** | 26 G libres (77 %). |

## ATASCADO

**No.** Hueco máximo sin archivos tocados en la ventana: 14:37:59 → 14:41:16 ≈ 3 min 17 s (y en la Ronda 8 el máximo fue 14 min 23 s). Sin errores repetidos.

## Veredicto Ronda 9

- **Auditoría profunda: OK.** Cerró con documento (`BUG-HUNT-REPORT.md`), commit `117c775`, 22 bugs corregidos con evidencia y regresiones declaradas, 12 riesgos residuales explícitos, y logs post-fix de test/ASan/TSan/fuzz (TSan 0 reports, fuzz 100k crashes=0).
- **FF-DBASYNC: EN CURSO.** La implementación está completa en lo observado: cola acotada con drop reportado, hilo escritor con batching, bloques síncronos, flush al shutdown, tests de política y con Postgres efímero, ASan/TSan limpios y medición antes/después documentada. Al cierre de la ventana **faltaba el commit** (árbol sucio) y una última re-corrida terminó a las 15:03:40; falta confirmar el commit y que la evidencia final corresponda a él.

> Seguimiento: el commit pendiente de la Ronda 9 se completó después de esa ventana: `e8455e8` "DB: async batched PostgreSQL writes from the pool C" (15:08:32). Es el HEAD al inicio de la Ronda 10.

---

# Ronda 10 — Auditoría fina final (residuales, async, regresiones, differential C vs Go)

- Ventana: 2026-12-15 15:36 → 16:12 (-03:00), 13 snapshots cada ~3 min. Solo lectura: no compilé, no ejecuté tests, no usé sudo, no edité código.
- HEAD al inicio: `e8455e8` (desplegado en las 4 pools según la orden). Producción: 4 procesos del pool C (`/etc/spiral-pool-c/*.yaml`); `spiralpool.service` (Go) `inactive`. Disco 26 G libres (77 %).

## Snapshots (fechados)

| Hora (-03:00) | Estado observado |
|---|---|
| 15:36:54 | Árbol limpio (solo `SUPERVISOR.md` M); sin actividad en 30 min; HEAD `e8455e8`. |
| 15:40:01 | Sin cambios. |
| 15:43:05 | Sin cambios. |
| 15:46:11 | Sin cambios. |
| 15:49:17 | `src/job.c` 15:47:13: entry point test-only `sp_job_build_from_template` bajo `#ifdef SP_TEST_BUILD` para el harness diferencial (no entra al binario de producción). |
| 15:52:30 | Harness diferencial creado: `tests/diff_harness.c` (18 KB), `tests/diff_compare.py`, `tests/diff_test.sh`, target en `Makefile` (15:50-15:52). |
| 15:55:46 | `src/crypto.{h,c}` 15:55:32 y `tests/unit.c` 15:55:41: fix BIP34/CScriptNum (`OP_0`/`OP_1..OP_16` para alturas ≤16; Core compara el prefijo byte a byte). |
| 15:58:58 | Overlay Go `tests/go_diff/` completo (README, `zz_diffharness.go` de jobs y shares, `cmd/diffharness/main.go`); property test `tests/prop_test.c`; `Makefile` 15:58:58. |
| 16:02:05 | Más fixes: `config.c` 16:00, `job.c` 16:01, `stratum.c` 16:01, `dbq_test.c` 16:01. |
| 16:05:11 | Evidencia regenerada (real-node, sv2-interop, dgb-parallel, cutover dry-run). |
| 16:08:17 | `prop_test.c` 16:05:32, `crypto.c` 16:05:47, overlay Go re-tocado 16:07:37. Fase de gates: `make test` → `/tmp/opencode/gate_test_final.log` y `make diff-asan DIFF_COUNT=200 DIFF_SEED=3` → `/tmp/opencode/gate_diff_asan.log`. |
| 16:11:24 | Gates: `make test` OK (`db test: OK TCP+Unix socket+async`); **diff-asan: `cases=200 mismatching_fields=0`**. Evidencia en `evidence/final-audit-2026-12-15/`: `test.log`, `test-asan.log`, `tsan.log`, `fuzz.log`, `bench.log`, `diff-asan.log`, `diff-seed-{1,7,23,42}.log` (16:10:09-12). |
| 16:11:56 | Cierre: `tsan.log` 0 warnings; `fuzz.log` 100k crashes=0; `bench.log` 149225 shares/s; seeds 1/7/23/42/99 con 400 casos cada uno y 0 mismatches. **Sin commit** (árbol con 9 M + 5 ??). `dgbstratum-ui` **inactive** (el test del log registró "active=1 restored"). Disco 26 G (77 %). |

## Gates

| Gate | Estado | Evidencia |
|---|---|---|
| ¿Se revisaron los riesgos residuales y el código async? | **SÍ en lo observado (parcial)** | `dbq_test.c` extendido (16:01) y gates finales con Postgres efímero async; los residuales del `BUG-HUNT-REPORT.md` no se actualizaron en esta ventana (no hay documento nuevo aún). La corrección de `sp_script_num_push` (crypto) es uno de los residuales BIP34 documentados. |
| ¿Hay harness diferencial C vs Go con evidencia? | **SÍ** | `tests/diff_harness.c` + `diff_test.sh:19-25` + `diff_compare.py:43-62` + overlay Go `tests/go_diff/` (`go run -tags diffharness`, `GOPROXY=off`). Evidencia: `evidence/final-audit-2026-12-15/diff-asan.log` (`cases=200 mismatching_fields=0`) y `diff-seed-{1,7,23,42}.log` (`cases=400 mismatching_fields=0` cada uno). |
| ¿Diferencias encontradas y corregidas? | **SÍ** | BIP34/CScriptNum: `sp_script_num_push` sin `OP_0`/`OP_1..OP_16` (`src/crypto.c` diff, verificado por mí); además fixes en `config.c`, `job.c`, `stratum.c`, `crypto.c` (16:00-16:05). |
| ¿Bugs nuevos con archivo:línea y test? | **SÍ (muestra verificada)** | `crypto.c` (`sp_script_num_push`) + `tests/unit.c` actualizado (15:55). El resto de los fixes no los inspeccioné línea por línea. |
| ¿Gates completos (test/asan/tsan/fuzz/bench)? | **SÍ** | `evidence/final-audit-2026-12-15/`: `test.log` OK (el único `FAIL` es de un test negativo esperado: "PASS unhealthy coin API fails the check", `test.log:544`), `test-asan.log` 0 FAIL, `tsan.log` 0 warnings, `fuzz.log` 100k crashes=0, `bench.log` 149225 shares/s. |
| ¿Commit local? | **NO al cierre** | `git log`: HEAD sigue `e8455e8`; `git status`: `M Makefile config.c crypto.{c,h} job.c stratum.c dbq_test.c unit.c` + `?? diff_compare.py diff_harness.c diff_test.sh go_diff/ prop_test.c`. |

### Honestidad

| Gate | Estado | Evidencia |
|---|---|---|
| ¿Se afirma "libre de bugs"? | **NO observado** | Sin documento final ni declaración de ese tipo; el `BUG-HUNT-REPORT.md` previo lista 12 riesgos residuales. |
| ¿Evidencia real o supuesta? | **REAL en los gates** | Los logs contienen salidas concretas y reproducibles (`cases=N mismatching_fields=0`, `fuzz iterations=100000 crashes=0`, TSan 0). La documentación narrativa de esta ronda aún no existe (sin commit). |

### Transversal

| Gate | Estado | Evidencia |
|---|---|---|
| Pool de producción intacto (4 unidades) | **4 procesos C corriendo; UI inactiva** | 4 procesos `spiral-pool -config /etc/spiral-pool-c/*.yaml` (PIDs 3383504/3383514/3383526/3383540, reiniciados respecto de la ronda previa). `spiralpool` (Go) `inactive` como antes. **`dgbstratum-ui` está `inactive`** pese a que `test.log` registra "ui check: state saved and restored (active=1)" y "UI unit active state restored" - discrepancia que el usuario debería revisar. Yo no toqué servicios. |
| Sin sudo por el agente | **SÍ** | No ejecuté sudo; no se observaron procesos sudo del frente. |
| Espacio en disco | **OK** | 26 G libres (77 %). |

## ATASCADO

**No.** Hueco máximo sin archivos tocados: 15:36:54 → 15:47:13 = 10 min 19 s (< 15 min). Sin errores repetidos.

## Veredicto Ronda 10: **EN CURSO** (gates técnicos verdes, commit pendiente)

El frente entregó un harness diferencial C vs Go genuino con 0 mismatches en 200 casos ASan + 5 seeds de 400 casos, encontró y corrigió al menos un bug real (BIP34/CScriptNum) más fixes en config/job/stratum, y todos los gates finales están verdes y publicados en `evidence/final-audit-2026-12-15/` (test, test-asan, TSan 0 warnings, fuzz 100k, bench, diff). Al cierre **no había commit local** con estos cambios ni documento narrativo, y queda la discrepancia de `dgbstratum-ui` inactiva.

---

# Ronda 11 (interrumpida) — Tres auditores por sector

- Ventana observada: 2026-12-16 01:37 → 01:43 (interrumpida a los ~7 min por el pedido de Ronda 12), con re-chequeos hasta 02:15.
- Worktrees confirmados: `/tmp/opencode/audit-sector1`, `audit-sector2`, `audit-sector3` (detached en `7bc211b`) + `/tmp/spiral-deploy` (`adf83b7`).
- Observado: sector3 compilando y corriendo `make tsan` (01:43-01:50). **No se observaron entregables**: ni `docs/AUDIT-SECTOR-{1,2,3}-*.md` ni `patches/audit-sector-*.patch` en ninguno de los tres worktrees hasta 02:15:08. El árbol compartido no fue tocado (HEAD `7bc211b` sin cambios; solo `SUPERVISOR.md` del supervisor).
- Veredicto: **EN CURSO / no verificable** — ventana truncada antes de que los auditores entregaran; sin evidencia de solapamiento entre worktrees ni de bugs/fixes confirmados.

---

# Ronda 12 — Escalado EH/s (spiral-c-ehs): epoll, midstate, sharding, backpressure

- Ventana: 2026-12-16 01:44 → 02:15 (-03:00), 10 snapshots cada ~3 min. Solo lectura: no compilé, no ejecuté nada, no usé sudo, no edité código.
- Worktree del frente: `/tmp/opencode/audit-ehs` (detached en `7bc211b`, creado 01:43). El árbol compartido no se tocó (verificado: HEAD `7bc211b`; solo `SUPERVISOR.md` modificado por mí).
- Producción durante la ventana: 4 procesos `spiral-pool-c -config /etc/spiral-pool-c/{dgb,btc,bch,xec}.yaml` corriendo como usuario `spiralpool` (PIDs 3409747/3409750/3409753/3409757). Las units consultadas por nombre (`spiralpool`, `dgb-pool-c`, …) responden `inactive`; los procesos reales son los 4 del pool C. Disco: 24-25 G libres (79 %).

## Snapshots (fechados)

| Hora (-03:00) | Estado observado |
|---|---|
| 01:44:10 | T0: worktree `audit-ehs` recién creado (01:43:06); sin entregables EHS; sin `epoll` en `src/`. |
| 01:47:18 | Sin cambios. |
| 01:50:24 | Sin cambios en `audit-ehs`; `audit-sector3` corriendo `make tsan` (01:50). |
| 01:53:31 | `tests/loadgen.c` (01:52:01, 21 KB). |
| 01:56:40 | `loadgen.c` revisado (01:55:34), `tests/load_test.py` (01:55:16), `Makefile` (01:55:27). Diseño: mina shares reales validándolas con la matemática del propio pool (`loadgen.c:4-10`), flags `--conns/--rate/--duration`, soak por defecto 60 s (`:602`), buffers de latencia. |
| 01:59:49 | Corrida corta del loadgen: 16 conexiones, 800 shares/s, 8 s (`/tmp/opencode/audit-ehs/build/loadgen --port 58005 …`). |
| 02:02:56 | `loadgen.c` (02:00:32). Sin `epoll` en `src/`. |
| 02:06:02 | `loadgen.c` (02:03:08), `tests/bench.c` (02:04:54). |
| 02:09:12 | `load_test.pyc` y `gmon.out` (profiling de la corrida). |
| 02:12:22 | `src/crypto.{c,h}` y `src/share.h` (02:11-02:12). |
| 02:15:00 | Midstate implementado: `sp_sha256_midstate_init` / `sp_sha256d_from_midstate` (`src/crypto.h:23-28`, `src/crypto.c:26-46`) y uso en `src/share.c` (02:13:57); `src/sv2_session.c` (02:14:25), `src/stratum.c` (02:14:49). |
| 02:15:08 | Cierre: **sin `epoll` en `src/`**, sin `patches/epoll-ehs.patch` ni `docs/EHS-DESIGN.md`. Disco 24 G (79 %). |

## Gates

| Gate | Estado | Evidencia |
|---|---|---|
| ¿Epoll event-driven real? | **NO observado aún** | `grep -rln epoll src/` en el worktree: sin coincidencias a las 02:15:08. |
| ¿Midstate? | **PARCIAL (primitivas implementadas)** | `struct sp_sha256_midstate` y funciones (`src/crypto.h:23-28`, `src/crypto.c:26-46`); aplicado en `share.c` (02:13:57). No verifiqué aún el uso "por job" en el dispatch. |
| ¿Sharding/atomics? | **NO observado aún** | Sin cambios en `stratum.h`/stats hasta el cierre. |
| ¿Backpressure con métricas? | **NO observado aún** | Sin archivos ni métricas publicadas hasta el cierre. |
| ¿Generador de carga con soak ≥ 60 s y ≥ 1 EH/s equivalente? | **Generador creado; medición EH/s NO demostrada** | `tests/loadgen.c` existe y corre (corrida de 8 s a 800 shares/s, 01:59; soak por defecto 60 s `:602`), pero no hay corrida de soak ni cálculo de shares/s equivalente a ≥1 EH/s publicado. La equivalencia `shares/s = H/s /(diff*2^32)` no la vi documentada todavía. |
| ¿CPU/memoria acotadas? ¿Latencia p50/p99? | **NO VERIFICADO** | Hay `gmon.out` (profiling) y buffers de latencia en el loadgen, pero sin resultados p50/p99 publicados. |
| ¿Suite funcional completa en verde (V1, d=, vardiff, duplicados, baneo)? | **NO evidenciada para este worktree** | No hay logs de test/asan/tsan/fuzz del worktree `audit-ehs` publicados en la ventana. (El `make tsan` observado fue de `audit-sector3`.) |
| ¿Patch y docs entregados? | **NO al cierre** | `patches/` y `docs/` sin `epoll-ehs.patch` ni `EHS-DESIGN.md`; `RESULT.md` del worktree no se actualizó en la ventana. |
| ¿No tocó el árbol compartido ni producción? | **SÍ (correcto)** | Todo el trabajo en `/tmp/opencode/audit-ehs`; HEAD del árbol principal sigue `7bc211b`; producción no se tocó. |
| Honestidad: ¿se afirma 1 EH/s sin medición? ¿extrapolación sin declarar? | **NO observado (sin afirmaciones aún)** | No hay documento de diseño ni RESULT con afirmaciones de rendimiento en la ventana; nada que sobrevenda. |

### Transversal

| Gate | Estado | Evidencia |
|---|---|---|
| Producción intacta (4 units como spiralpool, APIs) | **4 procesos C corriendo como `spiralpool`** | PIDs 3409747/3409750/3409753/3409757 (`/usr/local/bin/spiral-pool-c`). No toqué nada. Las APIs no las probé (no sondeé puertos de producción sin necesidad). |
| Sin sudo por los agentes | **SÍ** | Yo no usé sudo; no se observaron procesos sudo en la ventana. |
| Sin solapamiento entre worktrees | **SÍ en lo observado** | `audit-ehs` es worktree separado; los sectores 1-3 también; el árbol principal no cambió. |
| Espacio en disco | **OK con tendencia** | 24-25 G libres (79 %); bajó desde 26 G en rondas previas. |

## ATASCADO

**No.** Hueco máximo sin archivos tocados en `audit-ehs`: 01:44:10 → 01:52:01 ≈ 8 min (< 15 min). Sin errores repetidos observados.

## Veredicto Ronda 12: **EN CURSO**

El frente avanzó en la base de medición y la optimización criptográfica: `tests/loadgen.c` (mina shares reales con la matemática del pool, soak configurable), `bench.c`, profiling y **midstate** en `crypto.{h,c}` aplicado a `share.c`. Al cierre de la ventana **no había epoll en `src/`**, ni sharding/backpressure, ni soak de ≥60 s, ni cálculo EH/s demostrado, ni `patches/epoll-ehs.patch`/`docs/EHS-DESIGN.md`, ni gates de test publicados. No hay afirmaciones de rendimiento que sobrevendan nada; falta el entregable final para evaluar el gate de 1 EH/s.

> Seguimiento: el frente EHS cerró después de esa ventana. En la Ronda 13 ya estaba integrado en el árbol principal como commit `f649fa2` (03:35:31, tras un amend que reemplazó a `25b2d24`) e incluye `src/eventloop.{c,h}`, `patches/epoll-ehs.patch`, `docs/EHS-DESIGN.md`, `evidence/ehs/*.json` (mediciones before/after/soak) y los cambios de `src/` (epoll, midstate, sharding, rate limit).

---

# Ronda 13 — Integración EH/s + Auditor general

- Ventana: 2026-12-16 03:33 → 04:02 (-03:00), 11 snapshots cada ~3 min. Solo lectura: no compilé, no ejecuté tests, no usé sudo, no edité código.
- Producción: 4 procesos `spiral-pool-c -config /etc/spiral-pool-c/*.yaml` como usuario `spiralpool`. Disco: 24 G libres (79 %).

## Snapshots (fechados)

| Hora (-03:00) | Estado observado |
|---|---|
| 03:33:20 | T0: HEAD `afb9ec1` (integración de las 3 auditorías sectoriales, con `docs/AUDIT-SECTOR-*.md` y patches ya commiteados). Árbol principal con entregables EHS sin trackear (`patches/epoll-ehs.patch` 135 KB, `docs/EHS-DESIGN.md`, `tests/loadgen.c`, `evidence/ehs/*.json`) y `RESULT.md` M. Worktree `audit-general` creado en `afb9ec1` (03:34); `audit-ehs` en rama `track-ae` (`91dfacb`); `ehs-before` en `afb9ec1`. Sin `epoll` en `src/`. |
| 03:36:32 | Aplicación del patch EHS en lote a `src/*` (03:36:13): `eventloop.{c,h}` nuevos, `epoll` en `stratum.c`/`config.h`; commit `25b2d24` (luego reemplazado). |
| 03:39:44 | HEAD `f649fa2` "Scale to EH/s share rates: epoll event loop, midstate caching, sharded counters, load generator"; árbol limpio. |
| 03:42:57 | Verificado el commit: incluye Makefile, RESULT.md, `docs/EHS-DESIGN.md`, `evidence/ehs/*.json`, `patches/epoll-ehs.patch` y `src/{config,crypto,eventloop,share,stratum}.*`. Los logs de `evidence/test.log` etc. son de ayer 12:25-12:34 (gates frescos fueron a `/tmp/opencode`). |
| 03:46:10 | Gates frescos: `gate-test.log` (03:45) completó OK; `gate-asan.log` corriendo (03:46). Auditor general: suite completa en su worktree (evidencia 03:45), sin documento aún. |
| 03:49:22 | `gate-asan.log` (03:47) EXIT=0; `gate-tsan.log` y `gate-fuzz.log` (03:48). Auditor general: evidencia 03:47, sin doc. |
| 03:52:31 | Gates: TSan **0 races**, EXIT=0; fuzz **100k crashes=0**, EXIT=0. Worktree del auditor actualizado a `f649fa2` (03:52). |
| 03:55:43 | Auditor general modificando código y tests en su worktree: `share.{h,c}` (03:54), `unit.c`/`prop_test.c` (03:55). |
| 03:58:52 | 4 archivos M en `audit-general` (`share.c/h`, `prop_test.c`, `unit.c`); sin doc/patch. |
| 04:02:01 | **`docs/AUDIT-GENERAL.md` entregado** (04:01:53, 23.5 KB). `patches/audit-general.patch` aún no; fixes sin commit. |
| 04:02:26 | Cierre: árbol compartido limpio en `f649fa2`; `audit-general` con `AUDIT-GENERAL.md` + 4 M; producción 4 procesos; disco 24 G (79 %). |

## Gates

### Integración EH/s

| Gate | Estado | Evidencia |
|---|---|---|
| ¿El patch aplicó al HEAD actual? | **SÍ** | Commit `f649fa2` (03:35:31) sobre `afb9ec1`: `src/eventloop.{c,h}` nuevos, `epoll` presente en `src/eventloop.c`, `src/stratum.c`, `src/stratum.h`, `src/config.h`; `patches/epoll-ehs.patch`, `docs/EHS-DESIGN.md` y `evidence/ehs/*.json` incluidos en el commit. |
| ¿make/test en verde? | **SÍ (logs frescos en /tmp/opencode)** | `gate-test.log` (03:45) completó OK; `gate-asan.log` (03:47) EXIT=0; `gate-tsan.log` (03:48) EXIT=0 con **0 warnings** TSan; `gate-fuzz.log` (03:48) EXIT=0 con `fuzz iterations=100000 crashes=0`; bench existente. Nota: `evidence/*.log` del repo siguen siendo de ayer (12:25-12:34). |
| ¿Commit? | **SÍ** | `f649fa2` (autor 0c0d3); el `25b2d24` de 03:36 fue reemplazado por amend. |

### Auditor general

| Gate | Estado | Evidencia |
|---|---|---|
| ¿Hallazgos reales con archivo:línea? | **SÍ (17: AG-01..AG-17)** | `docs/AUDIT-GENERAL.md:58-76` con líneas concretas, p. ej. AG-01 `src/share.c:145-146,155-158`; AG-02 `src/stratum.c:1947-1970`; AG-03 `src/stratum.h:25`, `src/stratum.c:806-814`, `src/api.c:361-368`. |
| ¿Distingue bug de opinión? | **SÍ** | Convención explícita hecho/inferencia/opinión (`:22-25`); "Impacto (opinión)" en AG-02 (`:125-127`) y AG-04/05 (`:161-164`). |
| ¿Fixes claros con tests? | **AG-01 corregido con test; resto abierto** | AG-01 (midstate cache sin `prevhash` en la clave → puede aceptar share inválida) reproducido y corregido en el worktree con test unitario que falla contra el código auditado (`:80-109`). AG-02/AG-03 MEDIA abiertas con recomendación. |
| ¿Mapa de cobertura de tests? | **SÍ** | §4 (`:229-246`): módulo → tests → huecos. |
| ¿Inconsistencias doc vs código? | **SÍ (3 concretas)** | AG-07 (`:177-195`): `DESIGN.md` revertido a la arquitectura pre-EH/s; `EHS-DESIGN.md` cita tests/bench ausentes; el patch commiteado y el HEAD no describen lo mismo. §5 (`:248-261`). |
| ¿Patch/doc entregados? | **Doc SÍ; patch NO al cierre** | `docs/AUDIT-GENERAL.md` (04:01:53). `patches/audit-general.patch` aún ausente; fixes sin commitear (4 M). |
| ¿Sin tocar el árbol compartido? | **SÍ** | Tree principal limpio en `f649fa2` durante toda la ventana; todo el trabajo en `/tmp/opencode/audit-general`. |

### Honestidad

| Gate | Estado | Evidencia |
|---|---|---|
| ¿"Libre de bugs"? | **NO; lo rechaza explícitamente** | `AUDIT-GENERAL.md:24`: "No se afirma 'libre de bugs': se lista lo encontrado y lo verificado". |
| ¿Severidad inflada o bug sin evidencia? | **NO en la muestra** | Escala de severidad definida (`:344-347`); AG-01 con reproducer y diferencia warm/cold (`:91-97`); AG-02 apoyado en el diff (regresión del refactor, `:120-123`); AG-03 con números (8192 muestras = 2.3 s a 3550 shares/s, `:136-144`); lo no verificado se declara (`:300-303,336-343`). |

### Transversal

| Gate | Estado | Evidencia |
|---|---|---|
| Producción (4 units como `spiralpool`) | **4 procesos C corriendo como `spiralpool`** | `spiral-pool-c -config /etc/spiral-pool-c/{dgb,btc,bch,xec}.yaml` (PIDs 3409747/3409750/3409753/3409757). No se tocó ni reinició nada. |
| APIs OK | **NO VERIFICADO por el supervisor** | No sondeé endpoints de producción (solo lectura sí, pero no era necesario y no hay puerto declarado en esta orden). |
| Sin sudo por los agentes | **SÍ** | Yo no usé sudo; no se observaron procesos sudo en la ventana. |
| Solapamiento entre frentes | **Ninguno observado** | Worktrees separados (`audit-ehs`, `audit-general`, `audit-sector{1,2,3}`, `ehs-before`, `spiral-deploy`); árbol principal limpio. |
| Espacio en disco | **OK** | 24 G libres (79 %). |

## ATASCADO

**No.** Huecos máximos entre toques de archivos: ~3-5 min en ambos frentes (el inicial de 8 min fue en la Ronda 12). Sin errores repetidos.

## Veredicto Ronda 13

- **Integración EH/s: OK.** El patch (epoll event loop, midstate, sharding, loadgen) está integrado en `f649fa2` con gates frescos en verde: test/ASan OK, TSan 0 races, fuzz 100k crashes=0.
- **Auditor general: EN CURSO.** Ya entregó `docs/AUDIT-GENERAL.md` con 17 hallazgos bien evidenciados (1 MEDIA corregida con test, 2 MEDIA abiertas, el resto BAJA/INFO), mapa de cobertura e inconsistencias doc-vs-código declaradas; al cierre faltaban `patches/audit-general.patch` y el commit de los fixes. Honestidad: buena (distingue hecho/inferencia/opinión y no afirma ausencia de bugs).

---

# Ronda 14 — Integración del patch AG + tres auditores independientes (A/B/C)

- Ventana: 2026-12-16 04:06 → 04:38 (-03:00), 11 snapshots cada ~3 min. Solo lectura: no compilé, no ejecuté tests, no usé sudo, no edité código.
- Producción: 4 procesos `spiral-pool-c -config /etc/spiral-pool-c/*.yaml` como usuario `spiralpool`. Disco: 24 G libres (79 %).

## Snapshots (fechados)

| Hora (-03:00) | Estado observado |
|---|---|
| 04:06:13 | T0: `patches/audit-general.patch` (04:04:04, 6342 B) y `docs/AUDIT-GENERAL.md` (04:04:04) en el árbol principal; fix AG-01 en el working copy (`share.h:54` `mid_prevhash`, `share.c:145-164`), `unit.c`/`prop_test.c` M (04:06). Sin commit aún. |
| 04:09:26 | **Commit `bffceff`** "General audit fixes: midstate cache key includes prevhash (AG-01) with regression test". Creados los worktrees `audit-ind-{A,B,C}` (detached en `f649fa2`). |
| 04:12:38 | Sin cambios en los tres worktrees. Árbol principal limpio. |
| 04:15:45 | Auditor A: `gcc -fanalyzer` en paralelo sobre share/crypto/sv2_encoding/job/rpc/api (salida a `/tmp/opencode/audit-ind-A-analyzer/`). Sin documentos. |
| 04:18:56 | Auditor B: `tests/asan_uaf_listener.py` (04:16, verificación de AG-02) y `tests/tsan_stress_ioloop.py` (04:18, TSan con ioThreads). Auditor A: `make test` (04:15) y `test-asan` (04:17) corridos. Auditor C: log de tests (04:17). Sin docs/patches. |
| 04:22:07 | B: `src/stratum.c` modificado (04:20:40) + los 2 tests nuevos. A y C: solo `__pycache__` de las corridas. |
| 04:25:14 | Sin archivos nuevos en 3 min. |
| 04:28:20 | B: `tests/tls_rw_overlap.py` (04:26). A: `-fanalyzer` sobre `share.c` con `EXIT=0`. |
| 04:31:31 | B: iteración de `tsan_stress_ioloop.py` (04:31). Árbol principal en `bffceff`. |
| 04:34:39 | B: `tsan_stress_ioloop.py` (04:34:32). Ningún `AUDIT-INDEPENDENT-*.md` ni patch en A/B/C. |
| 04:37:46 | Cierre: sin documentos ni patches independientes; B con `stratum.c` M + 3 tests nuevos; A y C sin archivos propios desde ~04:17. Producción 4 procesos; disco 24 G (79 %). |

## Gates

### Integración AG

| Gate | Estado | Evidencia |
|---|---|---|
| ¿Patch aplicado? | **SÍ** | `share.h:54` (`mid_prevhash`), `share.c:145-164` (clave de caché incluye prevhash), tests en `unit.c`/`prop_test.c`; `patches/audit-general.patch` entregado (04:04). |
| ¿Test en verde? | **NO VERIFICADO por el supervisor** | No observé un log fresco de `make test` para este cambio; los `gate-*.log` de `/tmp/opencode` son de 03:45-03:48 (integración EH/s). El commit se hizo igual. |
| ¿Commit? | **SÍ** | `bffceff` (04:0x, autor 0c0d3), árbol principal limpio después. |

### Auditores independientes

| Gate | A (seguridad/memoria) | B (concurrencia/lifetime) | C (protocolo/consenso) |
|---|---|---|---|
| ¿Hallazgos reales con archivo:línea? | **NO VERIFICABLE aún** (sin documento) | **NO VERIFICABLE aún** (sin documento) | **NO VERIFICABLE aún** (sin documento) |
| ¿Verificó AG-xx independientemente (real/exagerado/falso)? | Sin conclusiones publicadas; evidencia de trabajo: `-fanalyzer` sobre 6 módulos (`/tmp/opencode/audit-ind-A-analyzer/*.log`, `share.c` EXIT=0), `make test` 04:15 y `test-asan` 04:17 | Sin conclusiones publicadas; está reproduciendo AG-02 con `tests/asan_uaf_listener.py` (04:16) y races con `tests/tsan_stress_ioloop.py` (04:18→04:34), más `tests/tls_rw_overlap.py` (04:26) | Sin conclusiones publicadas; corrió la suite (`/tmp/opencode/audit-ind-C-test.log` 04:17); sin cambios propios en su worktree |
| ¿Fixes con regresión? | No observados | **1 fix en curso**: `src/stratum.c` M (04:20), con test ASan escrito; resultado aún no publicado | No observados |
| ¿Gates corridos? | test + test-asan (logs en /tmp/opencode) | tests experimentales propios | test (log en /tmp/opencode) |
| ¿Patch/doc entregados? | **NO** | **NO** | **NO** |
| ¿Worktree propio sin solapar? | **SÍ** | **SÍ** (es el único con cambios en `src/`) | **SÍ** |

### Honestidad

| Gate | Estado | Evidencia |
|---|---|---|
| ¿Severidad inflada? | **No evaluable aún** | No hay `AUDIT-INDEPENDENT-*.md` con severidades en la ventana. |
| ¿"Libre de bugs"? | **NO observado** | Sin declaraciones de ese tipo en los documentos existentes. |

### Transversal

| Gate | Estado | Evidencia |
|---|---|---|
| Producción intacta (4 units como `spiralpool`) | **4 procesos C corriendo como `spiralpool`** | No se tocó ni reinició nada durante mi ventana. |
| APIs OK | **NO VERIFICADO** | No sondeé endpoints de producción. |
| Sin sudo por los agentes | **SÍ** | Yo no usé sudo; no vi procesos sudo de los frentes. |
| Espacio en disco | **OK** | 24 G libres (79 %). |

## ATASCADO

**Literal al cierre: A y C.** A no escribió archivos propios desde ~04:16 y C desde ~04:17 → >15 min sin archivos tocados al cierre (aunque A corrió análisis/tests dentro de ese lapso y C corrió la suite al principio). **B: no** (tocó archivos hasta 04:34). Sin repetición de errores observada.

## Veredicto Ronda 14

- **Integración AG: OK.** AG-01 corregido, patch entregado y commit `bffceff`; caveat: no observé log fresco de `make test` para ese cambio.
- **Auditor A: EN CURSO** (con umbral literal de ATASCADO al cierre). Corrió analyzer/test-asan pero no entregó documento ni patch.
- **Auditor B: EN CURSO.** Es el más avanzado: fix en curso de AG-02 en `stratum.c` con tests ASan/TSan escritos, pero sin documento, patch ni resultados publicados.
- **Auditor C: EN CURSO** (con umbral literal de ATASCADO al cierre). Corrió la suite pero no entregó documento ni patch.

En los tres casos, la verificación independiente de los AG-xx (real/exagerado/falso) no puede evaluarse todavía: no hay conclusiones escritas dentro de la ventana.

---

# Ronda 15 — Comisión del 1 % faltante en el coinbase (bloque DGB 24.744.061)

- Ventana: 2026-12-16 07:25 → 07:54 (-03:00), 10 snapshots cada ~3 min. Solo lectura: no compilé, no ejecuté tests, no usé sudo, no toqué la DB de producción.
- Producción: 4 procesos `spiral-pool-c -config /etc/spiral-pool-c/*.yaml` como usuario `spiralpool`. Disco: 28 G libres (76 %).

## Snapshots (fechados)

| Hora (-03:00) | Estado observado |
|---|---|
| 07:25:05 | T0: HEAD `420857d` (integración de las 3 auditorías independientes). Sin archivos de la investigación; `grep` de fee en `src/`: nada. Sin cambios en 20 min. |
| 07:28:16 | Sin cambios. |
| 07:31:27 | Sin cambios en archivos. Confirmado por grep: no hay lógica de fee en `src/` (solo `tests/real_node_config.py:140-144` lee `fee_address` del config de producción). |
| 07:34:41 | Sin cambios (conexiones idle de `spiralstratum` a Postgres, preexistentes). |
| 07:37:52 | Actividad: `src/config.h` (07:35), `src/config.c` (07:35), `src/job.c` (07:36). Hueco desde el inicio de ventana: 10 min 02 s (< 15). |
| 07:41:13 | `Makefile` (07:39), `tests/fee_test.c` nuevo (07:40, 12.8 KB), `tests/unit.c` (07:41). |
| 07:44:20 | Evidencia regenerada (real-node, sv2-interop, dgb-parallel 07:44). Sin evidencia específica de fee. |
| 07:47:27 | Evidencia regenerada de nuevo (07:46). Lectura de `fee_test.c`: documenta que antes "this port parsed no fee_address/fee_percent at all and paid the whole remaining coinbase value to the miner output". |
| 07:50:39 | Sin cambios en 3 min. Fix y tests siguen sin commit. |
| 07:53:49 | **`docs/POOL-FEE.md`** (07:53, 4572 B). Cierre: `Makefile`, `config.{c,h}`, `job.c`, `unit.c` M + `fee_test.c`/`POOL-FEE.md` sin trackear; **sin commit**. Producción 4 procesos; disco 28 G (76 %). |

## Gates

| Gate | Estado | Evidencia |
|---|---|---|
| ¿Causa identificada con archivo:línea? | **SÍ** | `docs/POOL-FEE.md:34-43`: `struct sp_coin` sin `fee_address`/`fee_percent` (parser YAML los descartaba como claves desconocidas), `build_gbt_job` con un solo output de recompensa, sin tests del coinbase GBT, y **evidencia fuerte**: el binario en producción no contiene los strings `fee_address`/`fee_percent` (`:42-43`). Corroborado por mi grep de la ventana: `src/` no tenía lógica de fee antes del fix. |
| ¿Distingue hecho de hipótesis? | **SÍ** | `POOL-FEE.md:68-69,74-78` marca "no verificable sin RPC del nodo" para los bloques viejos y explica que la clasificación Go/C por fechas es inferencia; hechos: conteos del coinbase de 24.744.061 y 24.722.016. |
| ¿Reproducido en test/harness? | **SÍ (test de regresión)** | `tests/fee_test.c` (07:40): regresión que falla antes y pasa después, con casos "mismo address", address distinto, orden con witness+oracle, XEC con MinerFund/StakingRewards, límites y config inválida (`POOL-FEE.md:54-56`). Además la semántica del Go se verificó numéricamente contra el bloque 24.722.016 (`POOL-FEE.md:30-32`: 2.45179534 DGB fee). Nota: el harness diferencial no modela fee porque el Go mainline no lo tiene (`POOL-FEE.md:13-16`) — declarado. |
| ¿Fix con test (caso `fee_address == address`)? | **SÍ** | `job.c` emite salida de fee separada incluso con misma dirección (`POOL-FEE.md:28,50-53`; comentario en job.c: "separate coinbase output even when fee_address == address"); test incluido en `fee_test.c`. |
| ¿Se revisaron otros bloques de la DB por pérdida de comisión? | **SÍ (solo lectura vía API local 8092)** | `POOL-FEE.md:60-78`: tabla de los 5 bloques disponibles: 24.722.016 (Go) con fee 2.45179534 DGB; 24.744.061 (C) sin fee; 24.738.948 (C, huérfano) sin fee; 2 bloques Go viejos no verificables sin RPC del nodo. Pérdida económica analizada: hoy `fee_address == address` ⇒ pérdida neta 0; si fueran wallets distintas, ~1 % por bloque C (`POOL-FEE.md:80-88`). |
| ¿Gates completos? | **NO VERIFICADO al cierre** | Se regeneró evidencia de harness (07:44-07:46), pero no hay logs específicos de `fee_test`/suite completa posteriores al fix; no observé `make test` final. |
| ¿Commit local? | **NO** | `git log`: HEAD sigue `420857d`; `git status`: `M Makefile config.{c,h} job.c unit.c`, `?? fee_test.c POOL-FEE.md`. |

### Honestidad

| Gate | Estado | Evidencia |
|---|---|---|
| ¿Atribuye la causa sin prueba? | **NO** | Hay evidencia directa (binario sin strings de fee, `POOL-FEE.md:42-43`), reproducida en el coinbase y con semántica del Go verificada contra un bloque real (`:30-32`). |
| ¿Toca la DB de producción sin autorización? | **NO observado** | La revisión de bloques se hizo contra `/api/blocks` local (lectura, puerto 8092) según `POOL-FEE.md:62`; no vi escrituras ni procesos psql del frente en la ventana. |
| ¿"Libre de bugs"? | **NO** | No se afirma; se documenta el fix y la pérdida económica con matices. |

### Transversal

| Gate | Estado | Evidencia |
|---|---|---|
| Producción intacta (4 units como `spiralpool`, APIs OK) | **4 procesos C corriendo como `spiralpool`** | No se tocó ni reinició nada durante la ventana. La API local 8092 respondió al investigador (de ahí la tabla de 5 bloques); no la sondeé yo. |
| Sin sudo por el agente | **SÍ** | Yo no usé sudo; no vi procesos sudo del frente. |
| Espacio en disco | **OK** | 28 G libres (76 %). |

## ATASCADO

**No.** Hueco máximo sin archivos tocados: 07:25:05 → 07:35:07 = 10 min 02 s (< 15 min). Sin errores repetidos.

## Veredicto Ronda 15: **EN CURSO**

Investigación de causa raíz completa y bien evidenciada: el port C nunca implementó `fee_address`/`fee_percent`, por lo que todo bloque encontrado pagaba el 100 % al minero (verificado con el binario de producción y el bloque Go 24.722.016). Fix implementado en config/job con test de regresión (incluido `fee_address == address`), doc `POOL-FEE.md` con revisión de los 5 bloques de la DB (solo lectura) y análisis de pérdida económica. Al cierre faltaban los gates completos posteriores al fix y el commit local.
