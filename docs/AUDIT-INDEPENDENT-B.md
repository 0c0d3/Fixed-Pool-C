# Auditoría independiente B/3 - concurrencia, lifetime y recursos

- Proyecto: `spiral-pool-c` (repo Fixed-Pool-C), C puro, en producción.
- Base auditada: `HEAD` = `f649fa283ed941462c8973bd223fb83f27e84e47`
  ("Scale to EH/s share rates: epoll event loop, midstate caching, sharded
  counters, load generator").
- Worktree: `/tmp/opencode/audit-ind-B` (`git worktree add ... HEAD`).
- Revisión independiente: no se tomó ningún informe previo como válido; todo
  lo de abajo sale de leer el código de nuevo y de reproducirlo. Los IDs
  `AG-xx` sólo se usan para mapear el pedido a mis hallazgos.
- Entregables: este informe y `patches/audit-independent-B.patch` (fixes de
  `src/stratum.c`/`src/main.c` + refuerzo de `tests/tsan_stress.py` y tres
  scripts de stress/reproducer nuevos).

## Alcance y foco

Carreras, deadlocks, ordenamiento de locks, refcounts y ciclos de vida,
señalización, fds, hilos/procesos, cola async (`dbq`) y su flush, shutdown, y el
event loop epoll nuevo frente a sesiones/broadcast/DB. Se revisó el árbol
completo (`src/*.c`, ~16k líneas) priorizando `stratum.c`, `eventloop.c`,
`dbq.c`, `db.c`, `job.c`, `api.c`, `sv2_session.c`, `sv2_noise.c`, `tls.c`,
`zmq.c`, `main.c`.

Entorno: Ubuntu, gcc 13, glibc, libmicrohttpd, PostgreSQL 16 efímero levantado
por los tests en `/tmp/opencode` (nunca la base de producción), TSan con
`setarch -R`, ASan/UBSan.

**Limitación de herramientas**: `valgrind`/`helgrind` no está instalado y no
hay sudo, así que no se pudo correr helgrind. La evidencia es TSan, ASan,
UBSan, reproducers y revisión manual. TSan no ve dentro de librerías no
instrumentadas (`libssl`, `libpq`): los races que viven ahí se marcan como
inferencia.

## Tabla de hallazgos

| ID | Hallazgo | Severidad | Evidencia | Estado |
|---|---|---|---|---|
| B-01 | UAF de `s->ip` en el listener: el hilo de sesión puede liberar la sesión antes del log (AG-02) | ALTA | ASan + TSan, `tests/asan_uaf_listener.py` | Corregido |
| B-02 | Data race en `pool->session_count`: lectura sin lock en `loop_accept` (AG-04/AG-05) | BAJA | TSan (ioThreads>1) | Corregido |
| B-03 | Data race en `pool->ban_count`: lectura sin lock en `pool_is_banned` (AG-04/AG-05) | BAJA | TSan (con banning) | Corregido |
| B-04 | Misma clase: lectura de `pool->live_sessions` sin lock en logs de stop/destroy | BAJA | Revisión (TSan no lo marcó) | Corregido |
| B-05 | El objeto SSL de una sesión TLS se usa concurrentemente (`SSL_read` del dueño vs `SSL_write` del broadcaster) | MEDIA-ALTA (latente) | Código + build instrumentado | **No corregido** (requiere cambio de diseño) |
| B-06 | `sp_db_close` puede colgarse para siempre en `pthread_join` si libpq queda bloqueado (sin timeout de recv del lado cliente) | BAJA-MEDIA | Código | No corregido |
| B-07 | Watchdog de `sp_db_flush` (`stmt_timeout+2s`, mín. 5s) puede ser menor que la espera de 10s de `db_acquire` y abandonar writes al shutdown | BAJA | Código | No corregido |
| B-08 | `SIGPIPE` se ignoraba recién después de levantar los listeners: ventana de arranque donde un write a peer cerrado puede matar el proceso | BAJA | Código | Corregido |

Sin deadlocks ni inversiones de orden encontradas (ver "Ordenamiento de
locks").

## Detalle

### B-01 (AG-02) - UAF de `s->ip` en el listener

**Hecho (código base)**: `listen_thread` acepta, crea la sesión con
`session_new()` (que la publica en `pool->sessions` con `refs = 1`) y le pasa
la propiedad al hilo detached con `pthread_create` (`src/stratum.c:1943-1957`
en la base). Después del create, el listener sigue leyendo `s->ip` para el log
(`src/stratum.c:1968-1969` en la base). El hilo recién creado puede terminar su
handshake (EOF, basura, fallo de alloc), llamar `session_unlink_and_release()`
y bajar el último ref a 0: `session_free()` libera `s`. El listener entonces
lee memoria liberada.

**Hecho (ASan)**: reproducido con `tests/asan_uaf_listener.py` (conexiones TLS
y SV2 que se cierran al instante, ~17k conexiones en 10 s):

```
==3674473==ERROR: AddressSanitizer: heap-use-after-free ...
READ of size 10 ...
  #1 __vsnprintf_chk
  #3 sp_log src/log.c:182
  #4 listen_thread src/stratum.c:1968
freed by thread T2072 here:
  #1 session_free src/stratum.c:1435
  #2 session_unlink_and_release src/stratum.c:602
  #3 sv2_session_thread src/stratum.c:1902
previously allocated by thread T6 here:
  #1 session_new src/stratum.c:1467
```

**Hecho (TSan)**: el mismo par aparece como
`heap-use-after-free ... vsnprintf ... listen_thread src/stratum.c:1968` con
`free ... session_free src/stratum.c:1435` desde `sv2_session_thread` y desde
`session_thread`, con `ioThreads: 4`.

**Inferencia**: es un UAF real de heap (no un falso positivo) y puede
corromper/crashear el proceso; la ventana es chica pero un cliente que conecta
y cierra (o manda basura) la agranda. El ASan report es prueba directa.

**Fix** (en `src/stratum.c`): copiar `s->ip` a un buffer local *antes* de
`pthread_create` y usar la copia en el log. Después del handoff el listener no
toca más la sesión. Post-fix: el reproductor ASan pasa (15k+ conexiones, 0
reports, dos corridas).

### B-02 (AG-04/AG-05) - `pool->session_count` sin lock

**Hecho (código)**: `loop_accept` loguea `L->pool->session_count` sin lock
(`src/stratum.c:1654` en la base) mientras otros hilos lo escriben bajo
`sessions_lock` (`pool_try_add_session` `:1997`, `session_unlink_and_release`
`:596`).

**Hecho (TSan, ioThreads=4)**:

```
WARNING: ThreadSanitizer: data race
  Write of size 8 ... pool_try_add_session src/stratum.c:1997 (mutexes: write M0)
  Previous read of size 8 ... loop_accept src/stratum.c:1654
...
  Write ... session_unlink_and_release src/stratum.c:596 (mutexes: write M0)
  Previous read ... loop_accept src/stratum.c:1654
```

**Inferencia**: en x86-64 un `size_t` alineado se lee/escribe atómicamente a
nivel hardware, así que el impacto práctico es un contador viejo en una línea
de log; formalmente es UB según C11 y TSan lo marca. Severidad BAJA.

**Fix**: leer el contador bajo `sessions_lock` en `loop_accept`.

### B-03 (AG-04/AG-05) - `pool->ban_count` sin lock

**Hecho (código)**: `pool_is_banned` calculaba `n` a partir de
`pool->ban_count` antes de tomar `sessions_lock` (`src/stratum.c:543` en la
base); `pool_ban` lo incrementa bajo el lock (`:566`).

**Hecho (TSan, banning on)**:

```
WARNING: ThreadSanitizer: data race
  Read of size 8 ... pool_is_banned src/stratum.c:543
  Previous write of size 8 ... pool_ban src/stratum.c:566 (mutexes: write M0)
```

**Inferencia**: `n` se usa sólo como cota del barrido sobre `bans[]`, que tiene
`SP_MAX_BANS` entradas fijas; un valor viejo no puede salirse del array, sólo
barrer una entrada menos. Sin impacto de memoria; UB formal. Severidad BAJA.

**Fix**: calcular `n` adentro de la sección crítica.

### B-04 - `pool->live_sessions` sin lock en logs

**Hecho (código)**: los mensajes de error de `sp_pool_stop` (`:2290` en la
base) y de `sp_pool_destroy` (`:2311`) leían `live_sessions` después de soltar
`sessions_lock`. Misma clase que B-02/B-03 (TSan no lo vio porque esos paths
no se ejecutaron en el stress).

**Fix**: copiar el valor bajo el lock y loguear la copia.

### B-05 - Uso concurrente del objeto SSL (TLS)

**Hecho (código)**:
- El hilo dueño de una sesión TLS lee con `sp_tls_read(s->tls_session, ...)`
  sin tomar `write_lock` (`src/stratum.c:1823`).
- `session_raw_write` escribe con `sp_tls_write(...)` tomando `write_lock`
  (`src/stratum.c:285-313`), y lo puede llamar otro hilo: `sp_pool_broadcast_job`
  (`:2360-2396`) manda `mining.notify` a toda sesión suscripta desde el hilo
  principal o el de ZMQ.
- Ambos hilos usan el mismo objeto `SSL` a la vez (el lock no cubre al lector).

**Hecho (runtime, build instrumentado)**: con una copia de `stratum.c` que
sólo observa (incrementa un flag alrededor de `sp_tls_read` y lo chequea antes
de `sp_tls_write`), el stress `tests/tls_rw_overlap.py` (8 clientes TLS
suscriptos escribiendo de forma continua durante 20 s) registró el
solapamiento: `TLS-RACE: SSL_write concurrent with SSL_read`. La
instrumentación no crea la carrera, sólo la observa.

**Inferencia**: OpenSSL no hace thread-safe un objeto `SSL`; `SSL_read` y
`SSL_write` concurrentes sobre el mismo `SSL` pueden corromper el estado de
record layer. Es un bug latente: no se manifestó como crash en 25 s bajo ASan,
pero la violación del contrato está probada. TSan no lo puede ver porque
`libssl` no está instrumentada.

**Recomendación (no aplicada)**: serializar todas las llamadas `SSL_*` del
objeto (un lock único) - simple pero puede bloquear al broadcaster hasta que
termine un read/write lento - o el diseño correcto: encolar los writes por
sesión y despertar al hilo dueño con un eventfd para que sea el único que toca
el `SSL`. Elegí no parchearlo: un lock ingenuo cambia una carrera latente por
un stall del broadcaster, y la cola por sesión es un refactor que merece su
propia decisión de diseño.

### B-06 - `sp_db_close` puede colgarse si libpq queda bloqueado

**Hecho (código)**: `sp_db_close` hace `sp_dbq_stop`, `sp_db_flush`, y
`pthread_join(db->writer)` (`src/db.c:1119-1126`). `sp_db_flush` tiene
watchdog y puede devolver -1 (se setea `abandon`), pero el join espera al
writer. Si el writer está dentro de un `PQexec` con la conexión colgada
(servidor que no responde, partición de red), libpq no tiene timeout de
recepción del lado cliente: `statement_timeout` lo aplica el servidor, y un
servidor inalcanzable nunca responde.

**Inferencia**: el shutdown puede quedar bloqueado indefinidamente pese al
"bounded drain". Severidad BAJA-MEDIA (operacional). Mitigación posible:
`PQsetnonblocking` + `poll` con deadline, o TCP keepalive/`tcp_user_timeout`,
o no joinear el writer en el shutdown y salir.

### B-07 - Watchdog de flush vs espera de conexión de 10 s

**Hecho (código)**: el watchdog de `sp_db_flush` es
`max(5 s, statement_timeout + 2 s)` (`src/db.c:1051-1056`); con el default
5 s da 7 s. `db_acquire` espera hasta 10 s por una conexión libre
(`src/db.c:156-157`). Si al shutdown la única conexión está ocupada (p. ej.
insert de bloque desde una sesión), el flush puede declarar stuck y
`sp_db_close` abandonar shares encoladas aunque el writer habría avanzado.

**Inferencia** (no reproducido de punta a punta): pérdida de writes en un caso
borde de shutdown. Severidad BAJA.

### B-08 - `SIGPIPE` tarde

**Hecho (código base)**: los listeners arrancan en `main.c:145` y
`signal(SIGPIPE, SIG_IGN)` se hacía recién en el bloque de señales
(`main.c:179`). En esa ventana, un `SSL_write` (TLS no usa `MSG_NOSIGNAL`) o un
write de libpq a un peer ya cerrado puede levantar `SIGPIPE` y terminar el
proceso.

**Fix**: `signal(SIGPIPE, SIG_IGN)` al comienzo de `run_server`, antes de abrir
DB y listeners (`src/main.c:128`).

## Observaciones (no son bugs)

- **O-1**: `handle_submit` corre en el hilo del loop epoll: el submit de bloque
  (`sp_job_submit_block`, RPC con hasta 3×20 s) y el insert síncrono del bloque
  en la DB frenan todas las sesiones de ese loop. No es una carrera; es una
  consecuencia de diseño del loop nuevo que conviene tener presente.
- **O-2**: `session_loop_write` usa `s->loop->ev`/`->tid`. Hoy es seguro sólo
  porque todo broadcaster se detiene antes de `sp_pool_stop` (API y ZMQ se
  joinean primero, y el loop se libera después del join). Un futuro caller que
  broadcastee durante el shutdown usaría un loop liberado.
- **O-3**: campos muertos: `pool->shutdown_lock` (se inicializa y destruye,
  nunca se usa), `pool->best_hash` (se escribe, nunca se lee), `s->unlinked`
  (se escribe, nunca se lee). Sin impacto.
- **O-4**: si una sesión del loop se desvincula con output pendiente y un
  broadcaster la mantiene viva, ese output ya no se flushea (el wake handler
  sólo recorre `L->sessions`). Sólo se pierde el último mensaje de una sesión
  que se está cerrando.

## Áreas verificadas sin hallazgos (con evidencia)

- **Ordenamiento de locks**: grafo revisado a mano: `sessions_lock`,
  `stats_lock`, `dups_lock`, `node_info_lock`, `write_lock`, `job->lock`
  (rwlock) + `refresh_lock`, `db->lock`, `flush_lock`, `dbq->lock`, y locks
  internos de MHD/OpenSSL. El único anidamiento entre locks del pool es
  `refresh_lock → job->lock` (`sp_job_manager_refresh`), más algún log tomado
  bajo `refresh_lock` (el lock del logger es hoja, nunca se toma otro lock
  debajo de él); las esperas con condición liberan su mutex. No se
  encontró ningún par ABBA. TSan con `second_deadlock_stack=1` no reportó
  lock-order-inversion en ninguna corrida.
- **Refcounts de sesión**: `refs/unlinked/next` se tocan sólo bajo
  `sessions_lock`; el broadcaster toma refs bajo lock y las suelta fuera;
  `session_free` corre sólo con `refs == 0`; `sp_pool_destroy` re-chequea
  `live_sessions` bajo lock antes de destruir objetos de sincronización. El
  único uso sin ref era B-01.
- **Cola async y flush**: anillo MPSC acotado, `push` nunca bloquea, `pop`
  drena después de `stop`, `pending` se compensa exactamente en cada camino
  (`pending_done`, push fallido), condición con `CLOCK_MONOTONIC`. Probado bajo
  TSan: `dbq_test` con 2 productores concurrentes y `db_test` con 8 hilos
  productores + flush concurrente + 4000 shares persistidas.
- **Shutdown**: API (`MHD_stop_daemon` espera al pool de 4 workers), ZMQ
  (join), loops epoll (join y cierre de sesiones), listeners (join), sesiones
  (shutdown de fds y espera de refs con deadline de 120 s), DB al final; si no
  drena, `_exit` en vez de liberar debajo de hilos vivos.
- **Event loop**: un fd por evento, `EPOLLET` con `EPOLLOUT` re-evaluado al
  modificar, `sp_ev_del` antes del free, listas por loop tocadas sólo por su
  hilo, `session_loop_write` despierta vía eventfd, y la copia de `s->ip`
  corregida.

## Gates finales (worktree `/tmp/opencode/audit-ind-B`, HEAD del fix)

Todos sobre el árbol final con los fixes:

| Gate | Resultado |
|---|---|
| `make` | OK |
| `make test` | EXIT=0 |
| `make test-asan` | EXIT=0 |
| `make tsan` (con `tests/tsan_stress.py` reforzado: ioThreads=4 + banning) | EXIT=0 |
| `make fuzz` | `fuzz iterations=100000 crashes=0 seed=1` |

Stress adicional propio (`tests/tsan_stress_ioloop.py`), binario TSan:

- `ioThreads` 2, 4, 8 y 12; 12-30 s cada uno; churn de conexiones/cierres,
  handshakes TLS válidos y basura, SV2 basura, API multi-hilo, broadcasts cada
  1 s y loadgen real.
- ioThreads=12: 31.370 conexiones, 1.120 shares aceptadas, 119 retargets de
  vardiff, **0 reports de TSan**.
- `tests/tsan_stress.py` original y `tests/sv2_test.py`/`tests/tls_test.py`
  bajo TSan: 0 reports.
- AG-02: `tests/asan_uaf_listener.py` contra ASan falla en la base
  (heap-use-after-free) y pasa post-fix.
- TLS overlap: `tests/tls_rw_overlap.py` contra el build instrumentado
  registra `SSL_write` concurrente con `SSL_read` (B-05).

## Cómo reproducir

```sh
cd /tmp/opencode/audit-ind-B
make -j"$(nproc)"

# UAF del listener (B-01): falla contra el binario ASan de la base,
# pasa con el fix
python3 tests/asan_uaf_listener.py build/spiral-pool-asan 10

# TSan multi-loop con TLS/SV2/API/vardiff (B-02/B-03/B-04)
make build/spiral-pool-tsan build/loadgen
TSAN_OPTIONS="halt_on_error=0 second_deadlock_stack=1" \
  setarch "$(uname -m)" -R python3 tests/tsan_stress_ioloop.py \
  build/spiral-pool-tsan --io-threads 4 --seconds 20 --loadgen build/loadgen

# Solapamiento SSL_read/SSL_write (B-05) contra un build instrumentado
python3 tests/tls_rw_overlap.py <spiral-pool-instrumentado> --seconds 20 --conns 8
```

## Riesgos residuales

- B-05 (TLS concurrente) sigue abierto: es el hallazgo más serio que dejo sin
  parchear, por requerir un cambio de diseño.
- B-06/B-07: shutdown de DB en escenarios de servidor colgado o conexión
  ocupada.
- La reproducibilidad de B-01 es probabilística (depende del scheduler); la
  evidencia es el report ASan y el razonamiento de ownership.
- No se pudo correr helgrind (no instalado, sin sudo) ni probar contra la DB o
  el nodo de producción (prohibido); los tests de DB usan un cluster
  PostgreSQL 16 efímero en `/tmp/opencode`.
