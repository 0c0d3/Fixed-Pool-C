# AUDIT-C-2 - Lógica, máquinas de estado y concurrencia

- **Repositorio:** Fixed-Pool-C (`spiral-pool-c/`), C puro, en producción.
- **Commit auditado:** `06b35adf565e1334a0f9027993f183a11960a804` ("Update SUPERVISOR.md").
- **Worktree de auditoría:** `/tmp/opencode/audit-c2` (HEAD) y
  `/tmp/opencode/audit-c2-pristine` (HEAD sin parche, usado sólo para reproducers).
- **Fecha:** 2026-12-17.
- **Revisión independiente:** no se usaron los informes de auditorías previas para
  llegar a los hallazgos; el código se leyó de nuevo y cada hallazgo se verificó
  contra el árbol o con un reproducer.
- **Alcance:** máquinas de estado de sesiones V1/SV2, authorize/subscribe/configure/
  submit, vardiff, dificultad manual, duplicados, baneo, timeouts, cierre y
  reconexión; event loop epoll (edge-triggered, backpressure, EAGAIN, escrituras
  parciales, cierre de fds, despertares perdidos, interacción con hilos TLS/SV2/
  broadcast/DB async); concordancias (locks, orden, refcounts, atómicos, cola
  MPSC, flush/shutdown, señales); semántica de protocolo (respuestas, códigos de
  error, extranonces, jobs, coinbase/merkle/target/version rolling, submitblock/
  BIP22).

## Resumen

| ID | Severidad | Estado | Título |
|----|-----------|--------|--------|
| C2-01 | Alto | **Corregido** | `SSL_read` concurrente con `SSL_write` sobre el mismo `SSL*` |
| C2-02 | Medio | **Corregido** | Plaintext pendiente de `SSL_read` no se drena (record > 4 KiB) |
| C2-03 | Medio | Abierto | Shares stale cuentan para el umbral de baneo |
| C2-04 | Bajo | Abierto | Un bloque encontrado puede perderse si el job se refresca |
| C2-05 | Bajo | Abierto | `submitblock` + INSERT de bloque síncronos dentro del hilo epoll |
| C2-06 | Bajo | Abierto | `read_full` (SV2/Noise) sin deadline absoluto: slowloris fija el hilo |
| C2-07 | Bajo | Abierto | `SSL_read` puede querer `POLLOUT`; el loop sólo espera `POLLIN` |
| C2-08 | Info | Abierto | Timeout de inactividad basado sólo en lecturas |
| C2-09 | Info | Abierto | Carrera de orden entre respuesta a subscribe y primer notify |
| C2-10 | Info | Abierto | `version_mask` se congela contra el job del momento del configure |
| C2-11 | Info | Abierto | El baneo no desconecta otras sesiones ya abiertas de la IP |
| C2-12 | Info | Abierto | SV2 cierra la conexión sin `OpenChannelError` si `nominal_hash_rate` es inválido |
| C2-13 | Info | Abierto | Heurística de act3 del handshake Noise basada en sleeps (ventana de 1 s) |

Además se verificó que un candidato inicial (**`PQresultStatus(NULL)` en `db.c`**)
**no es un bug** en esta libpq: `PQresultStatus(NULL)` devuelve `PGRES_FATAL_ERROR`
(probado con un programa contra libpq del sistema), por lo que el parche defensivo
se descartó para no meter ruido.

## Hallazgos

### C2-01 (Alto, corregido) - `SSL_read` concurrente con `SSL_write` sobre el mismo `SSL*`

**Hecho (código, HEAD):** en `src/stratum.c`, las sesiones TLS corren un hilo propio
(`session_thread`) que llama `sp_tls_read()` (`stratum.c:1843`) sin lock. En paralelo,
el broadcaster de jobs (`sp_pool_broadcast_job`, `stratum.c:2400`) llama
`send_notify()` para cada sesión suscrita y, para TLS, `session_raw_write()` ->
`sp_tls_write()` (`stratum.c:285-313`) tomando sólo `write_lock`. `write_lock` no
cubre la lectura: dos hilos usan el mismo objeto `SSL*` a la vez. El handshake previo
no cambia nada: `tls_ready` se publica después del handshake y el broadcaster espera
ese flag, pero el hilo de sesión sigue leyendo del mismo `SSL*`.

**Hecho (evidencia):** shim `LD_PRELOAD` que intercepta `SSL_read`/`SSL_write` y
detecta solapamiento **por objeto SSL** (tabla por puntero, contadores atómicos; un
primer shim sin tabla por objeto daba falsos positivos entre sesiones distintas y se
descartó):

- HEAD (`/tmp/opencode/audit-c2-pristine/build/spiral-pool`), 8 conexiones TLS,
  10 s: `TLS-RACE: SSL_read vs SSL_write on one SSL object` (1 reporte) -> FAIL.
- Parcheado, 16 conexiones TLS, 20 s: 0 reportes -> PASS.

**Inferencia (impacto):** OpenSSL documenta que un objeto `SSL` no es thread-safe.
El uso concurrente puede corromper buffers de registro/estado interno, producir
descifrado incorrecto, lecturas de memoria inválida o crash. No se observó corrupción
en 20 s; el reporte prueba el solapamiento, no el daño. TSan no lo ve porque libssl no
está instrumentada (hecho).

**Corrección:** sólo el hilo dueño de la sesión toca el objeto SSL. Las escrituras de
otros hilos se encolan en el buffer de salida acotado que ya usaba el camino epoll
(`SP_SESSION_OUT_MAX`, misma política de backpressure) y el dueño hace el flush al
inicio de su loop (poll de 250 ms). `session_flush_tls()` es el único llamador de
`SSL_write` fuera del handshake. Archivos: `src/stratum.c`, `src/tls.{c,h}`.

### C2-02 (Medio, corregido) - Plaintext pendiente de `SSL_read` no se drena

**Hecho (código, HEAD):** `session_thread` hacía una sola `sp_tls_read()` de 4096 bytes
por evento `POLLIN` (`stratum.c:1860-1885`). `SSL_read()` devuelve como máximo el
tamaño del buffer del llamador y **retiene el resto del record descifrado** dentro
del objeto SSL (`SSL_pending() > 0`). Si el socket ya no tiene más ciphertext,
`poll()` no vuelve a marcar `POLLIN` y el resto de la petición queda sin procesar
hasta que llegue más tráfico o el deadline de slowloris cierre la conexión.

**Hecho (evidencia):** test propio `tests/tls_pending_test.py` (incluido en el
parche): un único `sendall()` con `mining.subscribe` (user agent de 5000 bytes) +
`mining.authorize` en un solo record TLS > 4096 bytes.

- HEAD: FAIL, no llega la respuesta de authorize.
- Parcheado: PASS, llegan las dos respuestas.

**Corrección:** `sp_tls_pending()` (wrapper de `SSL_pending`) y el loop drena mientras
queden bytes pendientes además de ante `POLLIN`. El test queda wireado en
`make test` y `make test-asan`.

### C2-03 (Medio, abierto) - Shares stale cuentan para el umbral de baneo

**Hecho (código, HEAD):** en `handle_submit()` (`stratum.c:1017-1036`), todo error de
validación incrementa `s->invalid_count`; con `rc == 21` (job no vigente, es decir
share stale) también, y al llegar a `invalidSharesThreshold` se banea la IP y se
cierra la sesión. Las shares stale son normales justo después de un bloque nuevo:
las que estaban en vuelo llegan cuando el job ya cambió.

**Inferencia:** un minero honesto con ~10 shares en vuelo por conexión puede ser
baneado por un simple cambio de bloque; el daño es mayor porque el baneo tampoco
desconecta las otras sesiones de la IP (C2-11), pero sí impide reconectar por
`banDuration`. No se reproduce en los tests porque usan un template estático sin
cambio de job real. Recomendación: excluir `rc == 21` (y evaluar `rc == 23`) del
contador de baneo; el stat de stale ya existe por separado.

### C2-04 (Bajo, abierto) - Un bloque encontrado puede perderse si el job se refresca

**Hecho (código, HEAD):** `sp_job_submit_block()` revalida `jm->current.seq ==
validated->seq` y descarta el bloque si cambió (`job.c:1252-1258`), porque arma las
transacciones desde el `gbt` actual y el header/coinbase desde el snapshot validado:
mezclar plantillas produciría un bloque inválido. La ventana entre validación y
submit es de microsegundos, pero un refresh (mempool/ZMQ) dentro de esa ventana
descarta un bloque que era válido para el mismo tip.

**Inferencia:** pérdida de bloque extremadamente rara; es una decisión de diseño
conservadora, no un bug de corrección. Se documenta para que no se confunda con un
reject del nodo.

### C2-05 (Bajo, abierto) - `submitblock` + INSERT de bloque síncronos en el hilo epoll

**Hecho (código, HEAD):** `handle_submit()` corre dentro del hilo del loop epoll y,
para un bloque, ejecuta `sp_job_submit_block()` (RPC con reintentos y timeouts de
hasta 20 s cada uno) y `sp_db_record_block()` (adquiere conexión PG con espera de
hasta 10 s, timeout de statement). Durante ese tiempo **todas** las sesiones de ese
ioThread quedan sin servicio (lecturas, shares, timeouts, accept).

**Inferencia:** es head-of-line blocking, no corrupción. Con `ioThreads > 1` afecta a
una fracción; con 1, a todo el pool. Un bloque es raro, pero el retraso ante un nodo
lento es real. Recomendación futura: encolar el submit en un hilo de trabajo.

### C2-06 (Bajo, abierto) - `read_full` sin deadline absoluto (slowloris de frame)

**Hecho (código, HEAD):** `read_full()` (`sv2_noise.c:109-139`) usa un límite de
"sin progreso" de 30 s que se renueva con **cada byte** recibido. Un peer que gotea
1 byte cada ~9 s mantiene vivo el hilo de sesión SV2/Noise indefinidamente; el
`conn_timeout_s` del loop exterior no aplica porque el hilo está dentro del frame.
`write_full` sí acota (el progreso depende de que el peer lea).
**Inferencia:** DoS de recursos (hilo+fd por conexión, acotado por `maxConnections`),
no de memoria. Recomendación: deadline absoluto por frame/handshake.

### C2-07 (Bajo, abierto) - `SSL_read` puede querer `POLLOUT`

**Hecho (código):** `sp_tls_read()` devuelve `-2` tanto para `WANT_READ` como para
`WANT_WRITE` (`tls.c:159`), pero el loop de sesión sólo hace `poll(POLLIN)`
(`stratum.c:1837`). **Inferencia:** en un key update de TLS 1.3 que requiera escribir
la respuesta, la sesión no progresa hasta que llegue más tráfico del cliente. Es un
stall, no un deadlock, y la ventana es rara. No se reprodujo.

### C2-08 (Informativo) - Timeout de inactividad basado sólo en lecturas

`last_activity` se actualiza sólo en `recv`/`read` (`stratum.c:1695-1698` para el loop,
`1829` para hilos TLS/SV2). Un minero sano que sólo escucha (sin submits ni pings)
se desconecta a los `connection.timeout` (600 s por defecto). Con vardiff deshabilitado
y dificultad inicial alta, un minero chico puede tardar más de 10 min por share.
No es un bug si el timeout se interpreta como "sin tráfico entrante", pero conviene
saberlo.

### C2-09 (Informativo) - Carrera de orden subscribe/notify

`handle_subscribe()` marca `subscribed=1` bajo `sessions_lock` y recién después envía
la respuesta (`stratum.c:704-741`). Un broadcast concurrente puede enviar
`mining.notify` antes de la respuesta al `mining.subscribe`. Los mineros suelen
tolerarlo; un cliente estricto podría ignorar el job. Alternativa: enviar la
respuesta antes de publicar `subscribed`, aceptando perder un notify (el minero ya
recibe uno en el subscribe).

### C2-10 (Informativo) - `version_mask` congelada contra el job del configure

`handle_configure()` calcula la máscara efectiva como `coinMask & requested &
~base.version` con el job del momento (`stratum.c:1226-1252`). Si después cambia el
job y el daemon fija otro bit dentro de la máscara, el minero que "reemplaza" la
región enmascarada puede pisarlo; la validación usa OR (`share.c:263`), así que sólo
falla si el firmware limpia bits. Es una ventana de protocolo, no de memoria.

### C2-11 (Informativo) - El baneo no desconecta sesiones ya abiertas

`pool_ban()` sólo escribe la tabla de baneos; `pool_is_banned()` se consulta en
`session_new()` (`stratum.c:1485`). Las demás sesiones de la misma IP siguen activas
hasta que cierran por su cuenta. Coherente con "baneo de reconexión", pero conviene
documentarlo.

### C2-12 (Informativo) - SV2 cierra sin error ante `nominal_hash_rate` inválido

`open_channel_common()` devuelve `-1` sin enviar `OpenChannelError`
(`sv2_session.c:460`), y el loop cierra la conexión. El resto de los caminos
(identidad inválida, min extranonce, max channels) sí responden error. Es una
inconsistencia de protocolo menor.

### C2-13 (Informativo) - Heurística de act3 del handshake Noise con sleeps

`sp_sv2_noise_server()` decide si hay act3 con `poll(2s)`, `MSG_PEEK` y un loop de
`usleep(20000)` de hasta 1 s (`sv2_noise.c:1287-1359`). Si un act3 de 80 bytes llega
fragmentado más lento que 1 s, el código lo interpreta como "sin act3" y los bytes
restantes se leen como frame cifrado -> cierre. Es una ventana de compatibilidad
(la referencia Go no manda act3), no un problema de memoria; el comentario del
código ya la reconoce.

## Verificaciones sin hallazgo (hecho)

Revisado y consistente:

- **Conversiones de prevhash:** `sp_prevhash_display_to_stratum` seguida de
  `sp_prevhash_stratum_to_header` equivale a invertir los 32 bytes (cabecera
  little-endian). Composición verificada a mano.
- **Target/dificultad:** `sp_target_from_bits` replica `SetCompact` (incluye rechazo
  de mantisa negativa/cero y overflow > 256 bits); `sp_difficulty_to_target` y
  `sp_target_difficulty` son inversas con `maxTarget = 65535*2^208`; comparación
  `sp_target_meets` interpreta el hash little-endian correctamente.
- **Merkle:** generación de branches (`build_merkle_branches`) y
  `sp_merkle_root` coinciden con el árbol Bitcoin (incluye duplicado del último par
  impar); el branch[0] es el hermano de la coinbase.
- **Coinbase:** scriptSig con push BIP34 mínimo (`sp_script_num_push`, OP_0/OP_1..16
  para alturas chicas), tag, opcode de extranonce (`4 + extranonce2_size`), outputs
  en orden reward/fee/mandatorios/witness/oracle, witness commitment BIP141 y
  conversión a serialización segwit. Los writers están acotados.
- **Version rolling:** validación por `version = job.version | (bits & mask)`, rechazo
  de bits fuera de máscara y de rolling no habilitado; la máscara de V1 excluye bits
  fijados por el daemon.
- **`submitblock`/BIP22:** `null` = OK, `duplicate` = DUPLICATE, `inconclusive*` =
  INCONCLUSIVE (con prioridad a duplicate), resto ERROR; errores de transporte no se
  confunden con resultado nulo.
- **Detección de duplicados:** anillo de 4096 con buckets encadenados; la evicción
  desencadena el slot más viejo antes de reinsertar; la clave incluye en1, job, en2,
  ntime, nonce y version.
- **Cola MPSC (`dbq`):** condiciones con `CLOCK_MONOTONIC`, drop-on-full reportado,
  drain tras stop, batch deadline fijo, `pending` sólo bajo `flush_lock`, watchdog
  de flush por progreso de statements.
- **Refcounts de sesión:** el listener no toca `s` después de entregarlo al hilo
  (copia `ip` antes); broadcaster toma referencias bajo `sessions_lock`; unlink y
  liberación sólo con `refs == 0`; el epoll se desregistra antes del unlink.
- **Orden de locks:** `sessions_lock` -> `write_lock` sólo en caminos donde se
  sueltan antes de I/O; `stats_lock` y `sessions_lock` nunca anidados; `dups_lock`,
  `node_info_lock`, locks de DB y logger sin ciclos observados.
- **Epoll edge-triggered:** accept/read drenan hasta EAGAIN, escrituras parciales con
  `out_off`, registro de `EPOLLOUT` sólo si queda pendiente, `EPOLLRDHUP`, reintento
  de accept ante EMFILE/ENFILE, wake vía eventfd con drenaje hasta EAGAIN y sin
  pérdida de despertar (write posterior al drenaje genera un nuevo edge).
- **Backpressure:** tope de 64 KiB por sesión, crecimiento del buffer acotado (sin
  overflow en la aritmética), desconexión con log y contador ante overflow.
- **vardiff:** factor `target/EMA` acotado [0.5, 2], mínimo de shares, warm-up,
  retarget time y clamp a min/max; las shares se validan contra la dificultad del
  job con el que se enviaron en SV2.
- **SV2:** tabla de canales con slots dispersos, ring de jobs, extranonces 4+8
  consistentes con el push de coinbase (config exige `extranonce2_size == 8` cuando
  hay `port_v2`), dificultad por job, vardiff por canal, `SetTarget` antes del job
  nuevo, `SetNewPrevHash` por cambio de prevhash.

## Gates

Todos ejecutados en el worktree `/tmp/opencode/audit-c2` (nunca en producción).

| Gate | HEAD (06b35ad) | Tras el parche |
|------|----------------|----------------|
| `make` | OK | OK |
| `make test` | OK | OK (incluye `tls_pending_test.py`) |
| `make test-asan` | OK (`EXIT=0`) | OK (`EXIT=0`, 193 PASS) |
| `make tsan` | OK (`EXIT=0`) | OK (`EXIT=0`) |
| `make fuzz` | OK (`--fuzz 100000 --seed 1`) | OK |
| `tsan_stress_ioloop.py` (ioThreads=4, API, loadgen) | OK, 0 reportes | OK, 0 reportes |
| `v1_loop_stress.py` (propio, ASan, ioThreads=4) | - | OK |
| `tls_rw_overlap.py` + detector por objeto | FAIL (solapamiento) | PASS (0 solapamientos) |
| `tls_pending_test.py` | FAIL | PASS |

Notas de gates: `make test` y `make test-asan` incluyen las suites Python y de DB del
repo; `make tsan` incluye `dbq_test`, `db_test`, `tsan_stress.py` y `sv2_test.py`.
Los stress propios son `tests/tls_pending_test.py` (incluido en el parche) y
`v1_loop_stress.py` (churn de conexiones, peer que no lee, flood de pings sin leer,
RST/half-close y líneas parciales; no incluido en el repo).

## Correcciones entregadas

`patches/audit-c-2.patch` (sobre 06b35ad):

- `src/stratum.c`: C2-01 y C2-02. Se agrega `owner` a `sp_session`, se factoriza el
  manejo de overflow de salida, se encola la salida TLS de otros hilos y se drena el
  plaintext pendiente de OpenSSL.
- `src/tls.{c,h}`: `sp_tls_pending()`.
- `tests/tls_pending_test.py` + `Makefile`: regresión de C2-02 en `test` y `test-asan`.

No se parchean C2-03..C2-13: son decisiones de política/diseño o requieren cambios
mayores (hilo de submit, deadline de handshake, baneo por stale); quedan documentadas.

## Limitaciones

- No se usó la DB de producción ni sus datos: los tests de DB usan una base local de
  prueba.
- No se probó contra un nodo real: los gates usan plantillas estáticas y mocks.
- TSan no instrumenta libssl/libcrypto; la ausencia de reportes TSan no cubre el
  interior de OpenSSL (por eso se usó el detector por objeto para C2-01).
- Los stress son cortos (10-20 s), no soaks de horas; no se corrieron con miles de
  conexiones reales.
- No se afirma que el código esté libre de bugs: los hallazgos abiertos y las
  limitaciones anteriores son parte del resultado.
