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
