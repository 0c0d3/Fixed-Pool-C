# Auditoría de sector 3 - runtime, concurrencia, DB, API, config y ciclo de vida

- Proyecto: `spiral-pool-c` (repo Fixed-Pool-C), C puro.
- Base auditada: `adf83b7` (el worktree se creó desde `HEAD` = `7bc211b`, un
  commit que sólo agrega `CODE_OF_CONDUCT.md`; el código es idéntico al de
  `adf83b7`).
- SECTOR A (en profundidad): `src/main.c`, `src/api.c`, `src/db.c`,
  `src/dbq.c`, `src/db.h`, `src/dbq.h`, `src/config.c`, `src/config.h`,
  `src/vardiff.c`, `src/log.c` y sus headers.
- Foco: races/deadlocks, refcounts de sesión y cierre, cola async MPSC
  (pérdida/duplicación, flush, shutdown, overflow), transacciones libpq,
  ciclo de vida de hilos/procesos, señales, API (buffers, JSON escaping,
  concurrencia de microhttpd), config (libyaml, duplicados, defaults,
  overflow numérico) y manejo de errores.
- Entorno de verificación: Ubuntu 24.04, gcc 13.3, glibc, libmicrohttpd
  1.0.0, PostgreSQL 16 efímero levantado por `tests/db_test.sh` en
  `/tmp/opencode` (nunca la base de producción), TSan con `setarch -R`.

Método: lectura completa del sector; lista de candidatos; confirmación con
reproducer antes del fix (script ad hoc o test nuevo que falla contra el código
base); fix en el worktree `/tmp/opencode/audit-sector3`; regresión en la suite;
gates finales.

## Tabla de hallazgos

| ID | Hallazgo | Severidad | Evidencia | Fix | Test |
|---|---|---|---|---|---|
| S3-01 | Bytes no-UTF-8 de un minero/nodo envenenan el lote async de DB (se pierde el lote entero) y producen JSON inválido en la API | MEDIA | `src/db.c:480-483` (`copy_str`), `src/db.c:1128-1134`; `src/stratum.c:632-646`; `src/api.c:208-212,526-529`. Reproducido: `UTF8DB enqueued=2 written=0 failed=2` y `rows: 0`; el error del server es `invalid byte sequence for encoding "UTF8"` | `sp_utf8_sanitize()` en `src/log.c`; `clean_str()` en los tres entry points de `src/db.c`; `json_new_string()` en `src/api.c` | `tests/db_test.sh` (worker `bad??`, conteos) y `tests/api_test.py` (`/api/users` debe ser JSON UTF-8 válido con un worker no-UTF-8) |
| S3-02 | `database.async` (default documentado: on) se resetea a off si la clave no está en el YAML | MEDIA | `src/config.c:818` pasa `0` como default a `get_bool_opt` y pisa el `1` de `sp_config_init` (`src/config.c:665`); contradice `src/config.h:98-100`, `src/db.h:44-48` y `docs/DESIGN.md:139`. Reproducido: `async=0` para un config sin la clave | `get_bool_opt(d, "async", cfg->db.async, ...)` en `src/config.c` | `tests/unit.c`: config sin `async` ⇒ 1; `async: false` ⇒ 0 |
| S3-03 | libmicrohttpd corre con un solo hilo: un request lento (RPC al nodo, DB) bloquea toda la API, incluido `/health` | MEDIA | `src/api.c:949` (sin `MHD_OPTION_THREAD_POOL_SIZE`); llamadas bloqueantes en `src/api.c:240,262` y vía `sp_pool_node_info` (`src/stratum.c:703,720`). Reproducido con un nodo que demora: `/health while /api/stats is in a hung RPC: 6.01s ok=False` (antes) vs `0.00s ok=True` (después) | `MHD_OPTION_THREAD_POOL_SIZE` = 4 en `src/api.c` (`SP_API_THREADS`) | Nuevo `tests/api_slow_node_test.py` (falla contra el código base: `FAIL /health answered while /api/stats waits on the node (1.50s)`) |
| S3-04 | El watchdog de `sp_db_flush` abandona un lote lento pero vivo (>5 s): progreso sólo visible por lote terminado | MEDIA-BAJA | `src/db.c:1028-1031` con progreso medido sólo por `pending` (`src/db.c:1022-1025`). Reproducido con un lock de 6 s y statement_timeout 10 s: `slow-lock drain check failed (rc=-1 drain_ms=5002.2 hold_ms=6000)` (antes) vs `drain_ms=6013.84`, rc 0 (después) | Contador atómico de statements completados (`db_note_progress`) y watchdog `max(5 s, statement_timeout + 2 s)` en `src/db.c` | `tests/db_test.c`/`db_test.sh`: escenario `hold_lock_ms=6000` con `stmt_timeout_ms=10000` |
| S3-05 | `classified_block_status` devolvía un `static char out[32]`: carrera latente al concurrentizar el handler | BAJA (se vuelve MEDIA con S3-03) | `src/api.c:226` en la base | Buffer provisto por el llamador en `src/api.c` | Cubierto por S3-03 + el stress de API bajo TSan (0 reports) |
| S3-06 | `&api->pools[0]` se evalúa antes de chequear `pool_count`: UB (y `pools` puede ser NULL) | BAJA | `src/api.c:443,496` vs chequeo en `:449,503` | Mover la asignación después del chequeo (más `pools == NULL`) | Revisión + contrato de `sp_api_start`; sin test de binario (la API no arranca con 0 pools desde `main`) |
| S3-07 | El cache de `block_coin_column` se invertía: tras el INSERT sin `coin` exitoso se guardaba `1` | BAJA | `src/db.c:372-374` | Guardar `1` sólo si el INSERT con `coin` fue OK y `0` si el que funcionó fue el fallback | `tests/db_test.sh`: tabla `blocks_xec_nocoin_test` sin `coin`; probes en `pg.log` = 2 (antes) vs 1 (después) |
| S3-08 | `sp_dbq_pop_batch` espera la ventana completa del lote aunque el lote ya esté lleno | BAJA (latencia) | `src/dbq.c:149` (el wait no mira `n < max`) | Agregar `n < max` a la condición del wait | `tests/dbq_test.c`: lote lleno ⇒ retorna en <100 ms (antes ~250 ms) |
| S3-09 | Validación de config incompleta: moneda sólo-SV2 rechazada; colisión `api_port` con puerto stratum no detectada | BAJA | `src/config.c:1394` (sólo mira `port`/`port_tls` aunque `sp_pool_start` levanta `port_v2` aparte, `src/stratum.c:1706-1716`); sin chequeo de `api_port` | Aceptar `port_v2`; chequear colisión con `api_port` en `src/config.c` | `tests/unit.c` `test_config_ports` |
| S3-10 | `poolstats.poolhashrate` recibe `best_difficulty` (una dificultad, no un hashrate) | BAJA | `src/main.c:218-222` | Estimar `shares/s × dificultad × 2^32` (misma fórmula que la API) en `src/main.c` | Sin regresión automática (camino de integración con DB y samples): verificado por revisión |
| S3-11 | `/api` (sin barra) no pasaba por el chequeo de token (`strncmp(url, "/api/", 5)`) | BAJA | `src/api.c:907` | Chequear el prefijo `/api` exacto o `/api/...` | `tests/api_test.py` (los endpoints siguen 401/200 como corresponde) |

## Detalle

### S3-01 - UTF-8 inválido: lote de DB perdido y JSON inválido

Hecho (reproducido): un worker name con bytes `0xff 0xfe` aceptado por
`mining.authorize` (json-c no valida UTF-8) llega a `sp_db_record_share`. En
modo async se copia tal cual a `op.worker` y el INSERT multi-fila lo envía como
parámetro de texto. PostgreSQL en base UTF8 rechaza el lote completo:
`ERROR: invalid byte sequence for encoding "UTF8": 0xff`, con
`failed=2` y las dos shares (la mala y una buena de otro minero) sin
persistir. En modo sync pasa lo mismo con el INSERT individual. Además la API
emite esos bytes dentro del string JSON (json-c los re-emite), así que el
dashboard recibe un body no-UTF-8.

Inferencia: cualquier minero puede causar pérdida de shares de terceros (hasta
`batchSize` por share enviada) y romper el panel mientras esté conectado.

Fix: `sp_utf8_sanitize()` reemplaza por `?` cada byte que no forma parte de una
secuencia UTF-8 válida (rechaza overlongs, surrogates y > U+10FFFF). Se aplica
en `sp_db_record_share`/`sp_db_record_block`/`sp_db_upsert_miner` (cubre V1,
SV2 y cualquier caller) y a toda string de la API vía `json_new_string`.

Test: `tests/db_test.sh` escribe una share con worker `bad\xff\xfe` en cada
corrida y exige 5 filas `bad??` (antes: el lote entero fallaba y los conteos no
cerraban); `tests/api_test.py` autoriza `w\xff\xfe` y exige que `/api/users`
sea UTF-8 decodificable y JSON parseable (antes: `FAIL`, UnicodeDecodeError).

### S3-02 - `database.async` default

Hecho: `parse_database` siempre ejecuta `get_bool_opt(d, "async", 0, ...)`;
cuando la clave no está, `get_bool_opt` escribe el default (`0`) en
`cfg->db.async`, borrando el `1` que puso `sp_config_init`. Un config de
Spiral (que no tiene la clave) queda con escritura sincrónica pese a que
DESIGN/db.h/config.h documentan async por default. `config/config.example.yaml`
sí la trae, así que el ejemplo no lo muestra.

### S3-03 - API de un solo hilo

Hecho: `MHD_start_daemon` no recibe `MHD_OPTION_THREAD_POOL_SIZE`, por lo que
un único hilo atiende todos los handlers. Los handlers hacen RPC secuenciales
(`getblockhash` por bloque, `getmininginfo`/`getnetworkinfo` vía
`sp_pool_node_info`) y consultas a PostgreSQL. Con un nodo que acepta la
conexión y no responde, `GET /api/stats` queda esperando el timeout de RPC
(20 s × 3 intentos) y `/health` no se atiende hasta que termina. Reproducido
con un nodo falso que contesta los 2 RPC de arranque y luego demora 3 s:
`/health` tardó >1.5 s (test) / 6 s (script ad hoc) antes del fix.

Fix: pool de 4 workers (`SP_API_THREADS`). Todos los accesos compartidos del
handler ya están protegidos (getters de `sp_pool` con sus locks, `sp_db` con
su pool de conexiones, `sp_rpc_call` sin estado compartido, `json-c` por
objeto) y el buffer estático de S3-05 se eliminó.

Test: `tests/api_slow_node_test.py`; además el stress ad hoc de sesiones +
API (8 hilos de requests concurrentes) bajo TSan: 0 reports.

### S3-04 - Watchdog de flush

Hecho: `sp_db_flush` mide progreso con `pending`, que sólo baja cuando el lote
completo terminó. Un lote con varios statements lentos (locks de tabla, INSERT
grande) supera los 5 s sin que nada esté colgado; al apagar, `sp_db_close` marca
`abandon` y descarta lo que quede en la cola. Reproducido con un lock de 6 s:
`rc=-1` a los 5002 ms con la lógica vieja.

Fix: `db->progress` se incrementa (atómico) después de cada statement libpq del
lote (BEGIN, INSERTs, singles, COMMIT/ROLLBACK); el watchdog se resetea con
cada statement completado y su valor es `max(5 s, statement_timeout + 2 s)`.

### S3-05 / S3-06 - API

- S3-05: el `static char out[32]` de `classified_block_status` era seguro sólo
  porque el handler era monohilo. Ahora el buffer lo provee el llamador.
- S3-06: `struct sp_pool *pool = &api->pools[0];` se ejecutaba antes de
  `if (api->pool_count == 0) return NULL;`. Con `pools == NULL` es UB formal
  aunque el chequeo posterior impida el uso. `sp_api_start` es público y acepta
  `pool_count == 0`.

### S3-07 - Cache de columna `coin` en blocks

Hecho: cuando `blocks_<pool>` no tiene columna `coin`, el primer INSERT falla
con 42703, se reintenta sin ella y, al ser exitoso, el código guardaba
`block_coin_column = 1` (al revés). Cada block siguiente volvía a probar la
variante con `coin` y fallaba primero. Verificado contando los statements en
error del log del servidor: 2 probes por corrida antes, 1 después.

### S3-08 - Ventana de lote

Hecho: en `sp_dbq_pop_batch`, tras juntar `max` operaciones, el wait por más
operaciones no miraba `n >= max`, así que el lote lleno esperaba igual
`batch_ms`. El test nuevo exige retorno en <100 ms con `batch_ms=250`.

### S3-09 - Validación de config

- `stratum_v2_port` se parsea y `sp_pool_start` levanta su listener de forma
  independiente, pero la validación exigía `stratum.port` o `port_tls`. Un
  pool sólo-SV2 no arrancaba. Se acepta `port_v2` y se corrigió el comentario
  obsoleto de `config.h` ("Stratum V2 not implemented").
- `api_port` no se comparaba con los puertos stratum: la colisión se detectaba
  recién al bindear la API, después de arrancar los pools, abortando todo el
  proceso. Ahora es error de config.

### S3-10 - poolhashrate

Hecho: `main` pasa `st.best_difficulty` como `pool_hashrate` de
`sp_db_record_poolstats`; `best_difficulty` es la mejor share (p. ej. 1e-9),
no H/s. La API calcula `shares/s × dificultad × 2^32`; se usa la misma
estimación para la fila de `poolstats`.

## Riesgos residuales (no corregidos)

| ID | Riesgo | Evidencia | Por qué queda |
|---|---|---|---|
| R-01 | `sp_db_close` no es seguro con productores concurrentes: destruye cola, wctx y conexiones; un `sp_db_record_share` en vuelo usa memoria liberada | `src/db.c:1066-1107`; `src/main.c:238-260` depende de que `sp_pool_stop` drene sesiones | Contrato de ciclo de vida: `main` ya garantiza el drenado (o `_exit`). Documentado, no hay API de "cerrar compartido" |
| R-02 | La API puede amplificar RPC: hasta 200 `getblockhash` secuenciales por request y por bloque pendiente, repetidos en cada poll de `/api/stats`, `/api/pool`, `/api/users`, `/api/blocks` | `src/api.c:219-284,334-363` | El pool de hilos aísla `/health`, pero un nodo lento sigue ocupando workers. Fix propuesto: cache TTL por (height,hash) + tope por request |
| R-03 | Archivos del dashboard: `O_NOFOLLOW` sólo en el último componente; un symlink en un subdirectorio de `dashboard_dir` escapa del directorio | `src/api.c:816-817` | `dashboard_dir` es configurado por el operador (confianza local). Se podría usar `openat2(RESOLVE_BENEATH)` |
| R-04 | `db_acquire` espera 10 s como máximo; si todas las conexiones están ocupadas, un bloque encontrado puede no persistirse (sólo queda el log) | `src/db.c:149-178`, `src/db.c:1149-1158` | Requiere contención extrema; el bloque se loguea igual. Recomendación ya documentada: `maxConnections >= 3` |
| R-05 | Vardiff mide intervalos con `time_t` (segundos): shares sub-segundo se tratan como 1 ms | `src/vardiff.c:52` | El EMA y el clamp de factor corrigen el ajuste; precisión sólo gruesa |
| R-06 | Señales instaladas después de arrancar pools y API: un SIGTERM en el arranque mata el proceso sin drenar la cola | `src/main.c:172-180` | Ventana de arranque; el drenado es best-effort por diseño |
| R-07 | Secretos no se limpian si falla la carga de config (`main.c:107-111`) o en `--check-config` (`main.c:112-116`) | `src/main.c` | El proceso termina; `sp_config_wipe_secrets` se aplica en las salidas normales |
| R-08 | Logs (texto/JSON) pueden contener UTF-8 inválido de strings de mineros/nodos | `src/log.c:78-106,144` | No rompe JSON de la API; journald tolera bytes inválidos. La sanitización de control chars ya existe |
| R-09 | RPC colgado en el hilo ZMQ o en `main` demora el shutdown (timeouts de 20 s × reintentos) | `src/main.c:204-207`, `src/zmq.c` | Comportamiento acotado por los timeouts de RPC |

## Gates finales (worktree `/tmp/opencode/audit-sector3`)

| Gate | Resultado |
|---|---|
| `make` (`-Wall -Wextra -Werror`, PIE/RELRO/NOW/FORTIFY) | OK |
| `make test` | OK |
| `make test-asan` | OK |
| `make tsan` | OK (0 reports de ThreadSanitizer) |
| `make fuzz` | OK (`iterations=100000 crashes=0 seed=1`) |

Evidencia adicional de concurrencia:
- Stress ad hoc de API + sesiones (8 hilos de requests HTTP concurrentes,
  4 readers y 4 churners de Stratum, rebroadcast cada 1 s) bajo TSan: 0 reports.
- `db_test.sh` bajo TSan incluye ahora 8 productores concurrentes + un hilo que
  llama `sp_db_flush` en paralelo, el escenario de lock lento y la tabla sin
  columna `coin`: 0 reports.

El patch `patches/audit-sector-3.patch` se verificó en un worktree limpio
(`/tmp/opencode/applycheck`, HEAD): `git apply --check` + `git apply`,
`make` y las regresiones nuevas (`unit_tests`, `dbq_test`, `api_test`,
`api_slow_node_test`) pasan ahí también.

## Cómo reproducir

```sh
# worktree
git -C "/home/e/Documentos/Proyecto predeterminado/spiral-pool-c" \
    worktree add /tmp/opencode/audit-sector3 HEAD
# aplicar el patch
git -C /tmp/opencode/audit-sector3 apply /ruta/audit-sector-3.patch
# gates
make -C /tmp/opencode/audit-sector3
make -C /tmp/opencode/audit-sector3 test
make -C /tmp/opencode/audit-sector3 test-asan
make -C /tmp/opencode/audit-sector3 tsan
make -C /tmp/opencode/audit-sector3 fuzz
```
