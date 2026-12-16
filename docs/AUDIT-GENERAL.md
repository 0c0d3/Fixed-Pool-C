# Auditoría general — spiral-pool-c (revisión holística del sistema)

- **Proyecto**: `spiral-pool-c` (repo Fixed-Pool-C), C puro, en producción como
  usuario `spiralpool`.
- **Base auditada**: `f649fa2` ("Scale to EH/s share rates: epoll event loop,
  midstate caching, sharded counters, load generator"), el HEAD final tras el
  amend que integró los cambios de `src/` del frente EH/s. El árbol de `src/`
  fue leído completo en esa versión.
- **Worktree**: `/tmp/opencode/audit-general` (detached en `f649fa2`). No se
  tocó el árbol compartido salvo la entrega de este documento y
  `patches/audit-general.patch`.
- **Alcance**: todo `src/` (~15 000 líneas) como sistema, con foco en las
  costuras entre módulos y en el código nuevo del event loop epoll y la cola
  async. Se leyeron también `Makefile`, `tests/`, `docs/` y los informes
  previos (`BUG-HUNT-REPORT.md`, `docs/AUDIT-SECTOR-*.md`, `RESULT.md`) para no
  re-reportar hallazgos ya corregidos.
- **Método**: lectura completa del código final; contraste con los informes
  previos; razonamiento de ordenamiento de locks, refcounts y ciclos de vida;
  reproducers ad hoc compilados contra los objetos reales del pool; gates
  estándar.

Convención: **hecho** = verificado leyendo el código o con un reproducer que
corre; **inferencia** = deducción razonada sin test directo; **opinión** =
juicio profesional. No se afirma "libre de bugs": se lista lo encontrado y lo
verificado.

## 1. Resumen ejecutivo

La arquitectura nueva del loop epoll es sólida en lo esencial: el ciclo de
vida de sesión con refcounts funciona (el loop es dueño de una referencia y el
broadcaster toma otras), el buffer de salida acotado no pierde bytes, el
eventfd no pierde despertares (drenar hasta EAGAIN con ET es correcto), y el
apagado ordenado (despertar loops → join → cerrar sesiones) es coherente. No
encontré corrupción de memoria en el camino del loop ni deadlocks nuevos.

Lo encontrado:

- **1 bug de correctitud corregido con test** (AG-01): la caché de midstate por
  sesión se indexa por `(version, merkle root)` pero el midstate cubre también
  el `prevhash` (primer bloque de 64 B del header). Con dos jobs que comparten
  merkle y versión pero no prevhash, la validación cacheada devuelve un hash
  distinto de la validación fría y puede **aceptar una share que no cumple el
  target**. Reproducido; corregido en el patch con test unitario que falla
  contra el código auditado.
- **2 MEDIA abiertas**: un use-after-free en el log del listener TLS/SV2
  (AG-02, introducido por el refactor EH/s) y la truncación del anillo de
  muestras de shares (AG-03), que a tasas EH/s hace que los hashrates de
  1/5/15 min de la API subestimen groseramente.
- **Bajas/INFO**: dos data races benignos (AG-04/05), volumen de log por share
  al nivel por defecto (AG-06), regresiones de documentación (AG-07), huecos de
  cobertura del loop (AG-08) y varios detalles de robustez.

No hay hallazgos ALTA en el código nuevo. Los riesgos residuales de las
auditorías previas siguen vigentes y se referencian en §6.

### Lo verificado como coherente (hecho)

- **Ordenamiento de locks**: no encontré anidamientos invertidos entre
  `sessions_lock`, `write_lock`, el rwlock del job, `stats_lock`, `dups_lock`,
  `node_info_lock` y los locks de DB. El broadcaster toma referencias bajo
  `sessions_lock` y lo suelta antes de escribir; `session_unlink_and_release`
  y `session_put_ref` liberan fuera del lock; los getters de la API sueltan
  `stats_lock` antes de tomar `sessions_lock`.
- **Refcounts y ciclo de vida**: cada sesión tiene la referencia del dueño
  (hilo o loop) más referencias temporales del broadcaster; se libera
  exactamente al llegar a 0. `sp_pool_stop` hace join de los loops antes de
  esperar `live_sessions`, así que ninguna sesión del loop sobrevive a su loop;
  las sesiones TLS/SV2 se desligan en su propio hilo.
- **Cola async de DB**: los productores nunca bloquean (descarte al llenarse),
  las operaciones se copian por valor (la cola no retiene punteros a la
  sesión), la contabilidad `pending` cuadra en push/descarte/pop y el writer
  drena tras `stop`. `main` para los pools (joins incluidos) antes de
  `sp_db_close`, así que no hay productor concurrente contra el cierre.
- **Event loop**: drenado hasta EAGAIN del socket y del eventfd (obligatorio
  con ET); sin pérdida de despertar (se appendea bajo mutex antes de `write`,
  y `EPOLL_CTL_MOD` re-reporta disponibilidad); buffer de salida acotado con
  compactación; `EPOLL_CTL_DEL` antes de liberar la sesión; sin reutilización
  peligrosa de fd porque cada fd listo aparece una vez por lote de
  `epoll_wait`.

## 2. Tabla de hallazgos

| ID | Hallazgo | Sev | Estado | Evidencia | Recomendación / test |
|---|---|---|---|---|---|
| AG-01 | Caché de midstate por sesión indexada por `(version, merkle)` sin el `prevhash`, que también forma parte del primer bloque hasheado | MEDIA | **CORREGIDO** (patch) | `src/share.c:145-146` (check), `:155-158` (fill); `src/share.h:44-55` | Incluir `prevhash` en la clave. Test: `tests/unit.c` (cache caliente con job A, validar job B con igual id/seq/merkle/versión y distinto prevhash == camino frío) |
| AG-02 | Use-after-free: el listener lee `s->ip` después de ceder la sesión a un hilo detached que puede liberarla | MEDIA | ABIERTO | `src/stratum.c:1947-1970` (`pthread_create` en 1953, log con `s->ip` en 1968-1969) | Copiar la IP a un buffer local antes de `pthread_create` (o loguear antes). Test determinista no factible; ver §3.2 |
| AG-03 | El anillo de muestras de shares (8192) trunca las ventanas de 1/5/15 min; a 3550 shares/s cubre 2.3 s | MEDIA | ABIERTO | `src/stratum.h:25`, `src/stratum.c:806-814` (productor), `src/api.c:361-368` (consumidor) | Agregación por buckets de tiempo (p. ej. 900 buckets de 1 s) o anillo dimensionado por tasa; ver §3.3 |
| AG-04 | Data race: `pool->session_count` leído sin `sessions_lock` en `loop_accept` | BAJA | ABIERTO | `src/stratum.c:1654-1655` vs escrituras en `:1997`, `:596` (bajo lock) | Leer bajo `sessions_lock` como `listen_thread` (`:1965-1967`) o volverlo `_Atomic size_t` |
| AG-05 | Data race: `pool->ban_count` leído sin lock en `pool_is_banned` | BAJA | ABIERTO (pre-existente) | `src/stratum.c:543` vs `:563-566` | Mover el cálculo de `n` dentro del lock |
| AG-06 | Cada share aceptada se loguea a INFO y el nivel por defecto es INFO; con logger con mutex global, a tasas EH/s esto domina el costo. Las mediciones EH/s usaron `warn` | BAJA | ABIERTO | `src/stratum.c:1070-1073`; `src/config.c:657`; `config/config.example.yaml:13`; `tests/load_test.py:158` | Bajar el log por share a DEBUG o rate-limitearlo; documentar el nivel usado en las mediciones |
| AG-07 | Docs vs código: `DESIGN.md` fue revertido a la descripción pre-EH/s (diagrama y texto de hilo por conexión, sin `ioThreads`/`rateLimit`/64 KiB); `EHS-DESIGN.md` cita tests y benchmarks que no están en el árbol | BAJA | ABIERTO | `docs/DESIGN.md:12-18, 27-34, 117-121`; `docs/EHS-DESIGN.md:47-57, 140-144`; `tests/bench.c`, `tests/prop_test.c`, `tests/unit.c` (sin los agregados EH/s, que sí están en `patches/epoll-ehs.patch`) | Restaurar la sección EH/s de DESIGN.md y aplicar los tests/bench del patch adjunto |
| AG-08 | Sin test automático directo del event loop: backpressure 64 KiB, `slow_peer_drops`, retry de `accept` con EMFILE, `ioThreads > 1`/`SO_REUSEPORT`, cierre con salida pendiente | BAJA | ABIERTO (parcial) | `tests/` (ningún test referencia `ioThreads`/`slow_peer`/eventloop); `make load` cubre multi-loop pero no está en `make test` | Test de integración con peer que no lee y con `ioThreads: 2`; ver mapa en §4 |
| AG-09 | `s->loop` y `s->watch` se inicializan después de publicar la sesión en `pool->sessions`; hoy es seguro sólo por el filtro `subscribed` del broadcaster | INFO | ABIERTO | `src/stratum.c:1500` (publica) vs `:1639-1647` (inicializa loop) | Inicializar loop/watch/lista antes de `pool_try_add_session` |
| AG-10 | Código muerto: `sp_session.unlinked` (escrito, nunca leído); `sp_v1_loop.idx` y `session_count` (mantenidos, nunca leídos); `slow_peer_drops` se cuenta pero no se expone en la API | INFO | ABIERTO | `src/stratum.c:96, 598, 1994`; `:113, 2151`; `:109, 1570-1571, 1647`; `src/stratum.h:125` | Quitar campos muertos o exponer `slow_peer_drops` en `/api/stats` |
| AG-11 | Aliasing de tipo efectivo: `sp_sha256_midstate_init` escribe un `SHA256_CTX` a través de un puntero a un array `uint64_t` (tamaño asertado, tipo no) | INFO | ABIERTO | `src/crypto.c:35-47` | Usar `union { uint64_t opaque[16]; SHA256_CTX ctx; }` o memcpy de ida y vuelta |
| AG-12 | `_Atomic` inicializados por `memset`/`calloc` en vez de `atomic_init` | INFO | ABIERTO | `src/stratum.c:2012`; `struct sp_session` calloc en `:1467` | `atomic_init` explícito o documentar la dependencia de gcc/x86-64 |
| AG-13 | Borde del tope de salida: `session_send_json` admite hasta 65536 B, pero el tope de 64 KiB rechaza 65536+`\n` y desconecta al peer | INFO | ABIERTO | `src/stratum.c:385-389` vs `:200-201` | Alinear ambos límites (p. ej. aceptar hasta `SP_SESSION_OUT_MAX - 1` en `session_send_json`) |
| AG-14 | El aceptar corre en el mismo hilo que valida shares: `pool_try_add_session` escanea O(n) sesiones por IP bajo lock y hace `calloc` por conexión | INFO | ABIERTO | `src/stratum.c:1610-1656`, `:1980-2005` | Lote de accept acotado por evento y contador por IP en hash |
| AG-15 | El broadcast serializa el mismo `mining.notify` una vez por sesión (O(N) JSON por job) | INFO | ABIERTO | `src/stratum.c:2360-2396`, `send_notify` `:435-468` | Serializar una vez y enviar el mismo buffer a todas las sesiones |
| AG-16 | `sp_pool_destroy` asume `sp_pool_stop` previo; si se llama con loops vivos libera `v1_loops` bajo los hilos | INFO | ABIERTO (contrato) | `src/stratum.c:2296-2331` vs `:2218` | Documentar el contrato o chequear `v1_loop_count > 0` |
| AG-17 | Con ET, un `accept4` con error transitorio (`ECONNABORTED`, `EPROTO`) corta el drenado del backlog sin garantizar un nuevo edge | BAJA | ABIERTO | `src/stratum.c:1619-1633` | `continue` en errores transitorios y `accept_retry = 1` para cualquier error distinto de EAGAIN |

## 3. Detalle

### 3.1 AG-01 (MEDIA, CORREGIDO) — La clave de la caché de midstate no cubre todo el bloque hasheado

Hecho. `share_header_hash` reutiliza el SHA256 tras el primer bloque de 64 B
si `(version, merkle root)` coinciden (`src/share.c:145-146`). Pero el primer
bloque del header es `version(4) || prevhash(32) || merkle(28)`: el `prevhash`
también es entrada del midstate y no está en la clave. `share_merkle_root`
tampoco lo cubre: su clave es `(job_id, job_seq, en2)`, y el `prevhash` no
participa del merkle root.

Reproducción (harness propio enlazado contra los objetos release):

```
job A: plantilla estática; cache init; validar share con A (cacheada) -> midstate de A
job B = A con prevhash[0] ^= 0xff, prevhash[31] ^= 0x01 (mismo id, seq, merkle, version)
validar la misma share con B:
  cacheada: rc=0  hash=fd49b70c…   (aceptada)
  fría:     rc=23 hash=b5df5380…   (low difficulty)
```

Inferencia sobre el disparador: en V1 requiere dos jobs del mismo `seq`… no:
requiere que cambie `prevhash` pero no el merkle root ni la versión, es decir
una reorganización a la misma altura con el mismo conjunto de transacciones,
mismo coinbase y mismos fees. Es raro, pero el efecto no es sólo un rechazo:
la share puede acreditarse con un hash que el minero no produjo. En SV2 el
mismo `share.c` valida con caché por canal, así que aplica igual.

Fix aplicado (`src/share.c`, `src/share.h`): la clave compara además
`header + 4` (el prevhash) contra `cache->mid_prevhash`, que se guarda al
llenar la caché. Test: bloque nuevo en `tests/unit.c::test_share_validation`;
contra el código auditado falla en 3 checks, con el fix pasa.

### 3.2 AG-02 (MEDIA, ABIERTO) — UAF del `s->ip` en el log del listener

Hecho. En `listen_thread` (TLS y SV2), tras `pthread_create` detached con la
sesión como argumento y sin tomar una referencia extra, el hilo listener
loguea `s->ip` (`src/stratum.c:1968-1969`). El hilo de sesión puede terminar y
llamar `session_unlink_and_release`, que libera la sesión cuando el refcount
llega a 0 (es el único dueño). La ventana es entre el `pthread_mutex_unlock`
del bloque que lee `cnt` y la lectura de `s->ip` en los argumentos del log.

Historia: el código previo al refactor logueaba una copia local `ip`; el
cambio EH/s reemplazó esas variables locales por `session_new()` y dejó el log
sobre `s->ip`. Es una regresión del commit auditado (evidencia concreta del
diff: `- ip` → `+ s->ip`).

Impacto (opinión): lectura de memoria liberada; en glibc rara vez segfaultea
(el heap queda mapeado), pero loguea basura y aborta en builds ASan. No es
explotable como escritura.

Test: no encontré una forma determinista de forzar el orden de scheduling;
el fix (copiar la IP antes de crear el hilo) elimina toda lectura posterior a
la cesión de propiedad y no puede romper nada. Mientras no se aplique, la
ventana queda abierta.

### 3.3 AG-03 (MEDIA, ABIERTO) — El anillo de muestras es una ventana por tasa

Hecho. `SP_SHARE_SAMPLES` es 8192 (`src/stratum.h:25`) y el anillo guarda las
últimas 8192 shares aceptadas (`src/stratum.c:806-814`). La API suma las
muestras con edad ≤ 60/300/900 s y divide por la ventana nominal
(`src/api.c:361-368`, `:434-440`). A 3550 shares/s (1 EH/s a diff 65536) el
anillo cubre 2.3 s:

- `hashrate1m` subestima ~26× (2.3 s de shares sobre 60 s);
- `hashrate15m` subestima ~390× (2.3 s sobre 900 s);
- lo mismo para `shares_15m`/`best_share` por worker.

Inferencia: no afecta la minería ni la contabilidad de shares (los contadores
atómicos `accepted`/`rejected` son exactos; el vardiff usa su propia EMA por
sesión, no el anillo); afecta el panel (hashrates y stats por worker) y
`best_share`/`pool_diff` de la ventana. La corrección es estructural (buckets
de tiempo), por eso no se parchea acá.

### 3.4 AG-04 / AG-05 (BAJA) — Data races en lecturas de contadores bajo lock

Hecho. `pool->session_count` se escribe siempre bajo `sessions_lock`
(`pool_try_add_session`, `session_unlink_and_release`) pero `loop_accept` lo
lee sin lock para el log (`src/stratum.c:1654-1655`); `listen_thread` sí lo
lee bajo lock (`:1965-1967`). `pool->ban_count` se escribe bajo lock en
`pool_ban` (`:560-567`) y se lee sin lock en `pool_is_banned` (`:543`,
pre-existente desde el fix del anillo de bans de la auditoría de sector 2).

Impacto (opinión): en x86-64 la lectura de un `size_t`/`time_t` alineado no se
rompe; el peor caso es un valor viejo (log desactualizado, ban que no se ve
hasta la próxima conexión). Es UB formal y TSan lo reportaría con `ioThreads >
1` o TLS+V1; el gate TSan actual corre un solo loop y no lo ejercita.

### 3.5 AG-06 (BAJA) — Log por share al nivel por defecto

Hecho. Cada share aceptada emite `SP_LOGI` (`src/stratum.c:1070-1073`) con
`fflush` bajo mutex global (`src/log.c:198-208`). El nivel por defecto es
`info` (`src/config.c:657`, `config/config.example.yaml:13`) mientras que las
corridas EH/s usan `warn` (`tests/load_test.py:158`). Las cifras de CPU de
`EHS-DESIGN.md`/`RESULT.md` no incluyen ese costo, que a 3550 shares/s son
3550 líneas/s y una serialización entre todos los loops. Recomendación: bajar
el log por share a DEBUG o rate-limitearlo, y declarar el nivel en las
mediciones.

### 3.6 AG-07 (BAJA) — Documentación vs código en el HEAD final

Hecho, tres inconsistencias concretas:

1. `docs/DESIGN.md` describe la arquitectura vieja (diagrama "listener thread
   → thread por conexión", `:12-18`; texto de `stratum.c` `:27-34`; sin
   `rateLimit` ni salida de 64 KiB `:117-121`). Contradice `src/stratum.c`.
2. `docs/EHS-DESIGN.md:140-144` cita "property test en `tests/prop_test.c`" y
   "test unitario cache-frío vs cache-caliente" que **no están** en el árbol
   final (sí en `patches/epoll-ehs.patch`). También `:47-57` publica números de
   `make bench` que `tests/bench.c` no puede reproducir porque perdió los
   benchmarks nuevos.
3. `patches/epoll-ehs.patch` (commiteado) contiene hunks de `tests/unit.c`,
   `tests/prop_test.c`, `tests/bench.c` y `docs/DESIGN.md` que no están
   aplicados en el árbol: el patch y el HEAD no describen lo mismo.

El patch de esta auditoría restaura el test de midstate en `prop_test.c` y el
test de evicción del anillo de duplicados (ambos ya escritos por el frente
EH/s y perdidos en el árbol final), además del test nuevo de AG-01.

### 3.7 AG-08 (BAJA) — Cobertura del event loop

Ver el mapa de §4. En síntesis: el camino feliz V1 está cubierto de punta a
punta por los tests Python (todos usan el loop por defecto), y el broadcast
concurrente por `tsan_stress.py`. No hay test de: peer que no lee
(backpressure y `slow_peer_drops`), `ioThreads > 1` (SO_REUSEPORT), retry de
`accept` bajo EMFILE, errores transitorios de accept (AG-17), cierre con salida
pendiente ni del borde de 64 KiB (AG-13). `make load` ejercita multi-loop y
throughput pero no es un gate.

### 3.8 AG-09 a AG-17

- **AG-09**: el invariante que hace segura la publicación temprana es
  "`subscribed` sólo se pone desde el hilo del loop, después de `s->loop = L`",
  más el release/acquire del atomic. Hoy se cumple; un futuro escritor desde
  otro hilo (p. ej. un kick administrativo) lo rompería. Inicializar antes.
- **AG-10**: campos mantenidos sin lectores; `slow_peer_drops` no aparece en
  `/api/stats` aunque `DESIGN.md`/`EHS-DESIGN.md` dicen que se cuenta.
- **AG-11**: el `_Static_assert` verifica tamaño, no tipo efectivo; es UB
  formal que hoy funciona. Un `union` lo vuelve correcto.
- **AG-12**: `memset` sobre `_Atomic` es aceptado por gcc/x86-64 pero no está
  garantizado por C11.
- **AG-13**: borde de un byte entre lo que `session_send_json` acepta y lo que
  el buffer de salida admite; un mensaje de 65536 B desconectaría al peer.
- **AG-14/15**: costo O(N) por conexión aceptada y por broadcast; no son bugs,
  son los próximos límites de escala del modelo.
- **AG-16**: `sp_pool_destroy` sin `sp_pool_stop` previo liberaría
  `v1_loops` bajo los hilos; el único llamador (`main.c`) respeta el orden.
- **AG-17**: con ET no hay re-entrega por nivel; un `ECONNABORTED` deja el
  backlog pendiente hasta la próxima conexión o el próximo retry (que sólo se
  arma para EMFILE/ENFILE/ENOBUFS/ENOMEM).

## 4. Cobertura de tests (mapa módulo → tests → huecos)

| Módulo | Tests que lo cubren | Huecos principales |
|---|---|---|
| `eventloop.c` | Ninguno directo; ejercitado por todos los tests V1 TCP vía el binario | Sin test unitario; `sp_ev_*` sólo por integración |
| Loop V1 (`stratum.c`) | `client_test`, `multiport`, `rpc_mock`, `api*`, `tls_test`, `real_node_local`, `tsan_stress`, fuzz (parser) | Backpressure/`slow_peer_drops`, `ioThreads>1`, EMFILE, close con salida pendiente, AG-17 |
| Broadcast/wake | `tsan_stress` (1 loop), tests con `job_rebroadcast` | Contención con 2+ loops |
| `share.c` validación | `unit`, `prop`, `diff_harness`, fuzz | El test de caché perdido en el árbol final (restaurado en el patch); clave de midstate (AG-01) |
| `crypto.c` midstate | `prop` (restaurado), `unit` | Sin test de la clave de la caché a nivel pool |
| `job.c` | `unit`, `rpc_mock`, `diff`, `prop` | Historial de jobs (por diseño) |
| SV2/Noise | `sv2_test`, `sv2_interop_local`, `sv2_channel_test`, `sv2_timeout_test`, `sv2_client` | Interop con mineros reales (declarado) |
| `db.c`/`dbq.c` | `db_test.sh`, `db_test.c`, `dbq_test` | Contrato de cierre con productores concurrentes (R-01) |
| `api.c` | `api_test`, `api_contract`, `api_slow_node` | Datos de ventana a alta tasa (AG-03) |
| `rpc.c` | `rpc_mock`, `rpc_error` | TLS contra nodo real |
| `config.c` | `unit` (YAML, puertos, defaults) | `ioThreads`/`rateLimit` en example config |
| `tls.c` | `tls_test` | — |
| `zmq.c` | Ninguno en `make test` | Sin publisher ZMQ en la suite |
| `main.c` ciclo de vida | `final_prod_local_test` (arranque/apagado) | Señal durante el arranque (R-06) |

## 5. Documentación vs código

- `docs/DESIGN.md` (arquitectura, rate limit, backpressure) describe el modelo
  previo al frente EH/s → AG-07.
- `docs/EHS-DESIGN.md` cita tests/benchmarks ausentes del árbol → AG-07.
- `RESULT.md:101-102` documenta la clave de la caché de midstate como
  `(version, merkle root)`: tras AG-01 pasa a incluir el prevhash. El resto de
  la sección EH/s de RESULT.md coincide con el código (contadores atómicos,
  `rateLimit` configurable, `ioThreads` 1-64, TLS/SV2 por hilo).
- `EHS-DESIGN.md` §3.4 dice que `slow_peer_drops` se incrementa: es cierto,
  pero no se expone (AG-10).
- `DESIGN.md` §5 dice que el baneo ocurre al superar `invalidSharesThreshold`;
  el rate limit sólo cierra la conexión, no banea (residual S2-12 de la
  auditoría de sector 2, sigue abierto).

## 6. Riesgos residuales heredados (sin cambios)

Se mantienen los declarados por los informes previos; los relevantes al
sistema completo:

1. Bloque encontrado en carrera de template se pierde como stale (S1-06;
   requiere historial de jobs/WAL).
2. `sp_db_close` no es seguro con productores concurrentes (R-01); `main`
   garantiza drenado previo.
3. RPC lento o colgado bloquea el hilo que lo hace: con el loop, un
   `submitblock` o un INSERT síncrono bloquea **todo** el loop (declarado en
   `EHS-DESIGN.md` §6). El API lo aísla con 4 workers (S3-03).
4. Ventana de duplicados de 4096 fingerprints: a 3550 shares/s cubre ~1.15 s;
   una re-entrega posterior se acredita dos veces (declarado; empeora con la
   tasa).
5. `ntime` estricto de V1 y worker del submit (S2-11), version rolling SV2
   (S2-13), bans por string de IP (S2-14), claves SV2 preexistentes sin
   validar permisos (S2-15), sonda act3 (S2-16), frames SV2 > 256 KiB
   (S2-10), decoders laxos (S2-09).
6. Precisión de target de share en `long double` (S1-10): ver §7, la
   conversión nueva es equivalente a la vieja.
7. Amplicación de RPC por la API (R-02), symlinks del dashboard (R-03),
   `db_acquire` 10 s (R-04), vardiff con `time_t` (R-05), señales durante el
   arranque (R-06), secretos no limpiados en errores de config (R-07).

## 7. Verificación independiente de afirmaciones del frente EH/s

- **Conversión dificultad→target** (`src/share.c:29-80`): escribí un
  diferencial propio contra la implementación previa (`fmodl`/`floorl` de
  `afb9ec1`) sobre 15 casos borde + 2 000 000 de dificultades log-uniformes en
  `[1e-9, 1e21]`: **0 discrepancias**. La extracción de mantisa es exactamente
  equivalente en x86-64 (y el razonamiento de exponente vale para cualquier
  `LDBL_MANT_DIG`).
- **Caché de validación**: confirmé el hueco de AG-01 con un reproducer
  independiente. Los tests de `prop_test` (midstate == hash completo sobre
  2000 headers aleatorios) se restauraron y pasan.
- **Gates**: ver §8. Todos pasan en el worktree final con el patch aplicado.
- **No verifiqué de forma independiente**: las cifras de throughput/latencia
  de `EHS-DESIGN.md` (dependen del host y del load generator; no las
  reproduje en esta pasada) ni el comportamiento bajo 1 EH/s real de hardware,
  que el propio documento declara fuera de alcance.

## 8. Gates finales

Ejecutados en `/tmp/opencode/audit-general` sobre `f649fa2` + el patch de esta
auditoría:

| Gate | Resultado |
|---|---|
| `make` (`-Wall -Wextra -Werror`, release) | OK, sin warnings |
| `make test` | OK |
| `make test-asan` | OK |
| `make tsan` | OK, 0 reportes de ThreadSanitizer |
| `make fuzz` (100 000, seed 1) | OK, 0 crashes |

`gcc -fanalyzer` sobre `eventloop.c`, `share.c` y `crypto.c` (los módulos
tocados por el frente EH/s que revisé en profundidad): sin warnings.

## 9. Reproducción

```sh
git -C "/home/e/Documentos/Proyecto predeterminado/spiral-pool-c" \
    worktree add --detach /tmp/opencode/audit-general f649fa2
cd /tmp/opencode/audit-general
git apply /ruta/audit-general.patch
make && make test && make test-asan && make tsan && make fuzz
```

El reproducer de AG-01 (prevhash distinto, misma identidad de job y merkle)
está en `tests/unit.c`; contra el código sin el fix falla en
`rc_warm == rc_cold`, `warm.error_code == cold.error_code` y
`memcmp(warm.hash, cold.hash)`.

## 10. Límites de esta auditoría

- Es una revisión de código + reproducers acotados, no una prueba formal ni
  una campaña de fuzzing nueva sobre el loop (el modo `--fuzz` no ejercita el
  event loop, sólo el parser de sesión).
- Los hallazgos de concurrencia (AG-04/05, AG-09) se basan en el modelo de
  memoria de C11 y en el código; el gate TSan actual no los dispara porque no
  corre multi-loop ni baneos concurrentes.
- La severidad es juicio profesional con la escala de las auditorías previas
  (ALTA = consenso/corrupción de memoria; MEDIA = share/bloque válido
  rechazado, aceptación indebida o disponibilidad; BAJA = borde/hardening; INFO
  = observación).
- No se tocó producción ni su base de datos.
