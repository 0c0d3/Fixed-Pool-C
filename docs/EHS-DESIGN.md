# Preparación del pool C para shares de escala EH/s

Estado: implementado y medido en este worktree (base `afb9ec1`). Este documento
registra el diseño, la matemática EH/s → shares/s, las mediciones antes/después
y los límites de lo demostrado. Nada de lo que sigue afirma 1 EH/s de hardware:
se sostiene la **tasa de shares** equivalente y se mide el costo del pool.

## 1. Matemática: EH/s → shares/s

Un share con dificultad `d` requiere, en promedio, `d × 2^32` hashes:

```
shares/s = H / (d × 2^32)
```

| Poder de hash | d = 65 536 | d = 1e6 | d = 1e9 |
|---|---|---|---|
| 1 PH/s | 3.55 shares/s | 0.233 | 0.000233 |
| 1 EH/s | **3 552.7 shares/s** | 232.8 | 0.233 |
| 25 EH/s | 88 800 shares/s | 5 820 | 5.82 |

A 1 EH/s y diff 65536 el pool debe procesar ~3550 shares/s (una cada 282 µs).
El objetivo de este track es sostener esa tasa y demostrar con medición cuánto
margen hay por encima.

**Qué del trabajo es independiente de la dificultad**: por share el pool arma
la coinbase, el merkle root, el header de 80 B y hace SHA256d + comparación
contra target. La búsqueda de nonce (el costo del minero) no la hace el pool.
Por eso un share minado a dificultad 1e-9 ejercita exactamente el mismo camino
del servidor que uno a dificultad 65536: misma cantidad de operaciones, mismo
tamaño de mensajes. Lo único que cambia es el valor del target con el que se
compara (y cuántos bytes compara antes de decidir, unos pocos ns).

## 2. Antes / después

### 2.1 Arquitectura

| | Antes (HEAD) | Después |
|---|---|---|
| I/O V1 | hilo por conexión, `poll` por sesión, escrituras bloqueantes con lock y tope de 30 s | un loop epoll edge-triggered por `ioThreads` (default 1), sesiones como estructuras en el loop, salida con buffer acotado |
| Aceptar | hilo aceptador + `pthread_create` por conexión | `accept4` en el mismo loop ET, hasta `EAGAIN` |
| Validación | 3 SHA256d EVP por share + scan lineal de 4096 duplicados + `fmodl` × 32 para el target | SHA256 directo (sin EVP), midstate y merkle cacheados por sesión, set de duplicados con hash encadenado, target por extracción exacta de la mantisa |
| Contadores | mutex global por share | atómicos |
| TLS / SV2 | hilo por conexión | hilo por conexión (justificado en §4) |
| Rate limit | 100 msg/s fijo por sesión | `rateLimit` configurable por sesión |

### 2.2 Microbenchmarks (`make bench`, mismo binario release)

| Operación | Antes | Después | Factor |
|---|---|---|---|
| `sp_share_validate` (cache fría) | 6 683 ns | 7 050 ns | ~1× (sin cambio real) |
| `sp_share_validate` con cache de sesión | — | **1 671 ns** | 4.2× vs cache fría |
| SHA256d(80 B) | 2 079 ns | 2 205 ns | ~1× |
| `sp_difficulty_to_target` | 1 993 ns | **74 ns** | 27× |
| chequeo de duplicado (anillo lleno) | 7 031 ns | **60 ns** | 117× |
| parse JSON de un submit | 2 572 ns | 2 644 ns | ~1× |
| build JSON de la respuesta | 997 ns | 1 025 ns | ~1× |

Valores de una corrida; la máquina es compartida y varían ~5-10% entre corridas.
Lo que importa son los factores de las filas optimizadas.

La tabla de duplicados pasó de un scan lineal de 4096 claves de 32 B (bajo
mutex global) a un anillo de fingerprints de 64 bits con índice hash
encadenado: 56 KB en vez de 128 KB, O(1) promedio. Una colisión de fingerprint
solo podría ackear un share como duplicado (nunca acreditarlo dos veces); con
4096 entradas la probabilidad es ~2^-64 por par y está documentada en
`share.h`.

El midstate reutiliza el estado SHA256 tras el primer bloque del header (64 B:
version + prevhash + mitad del merkle) y el merkle root se reutiliza cuando no
cambian job ni extranonce2. Es el caso normal de un ASIC: rola nonce (y a veces
ntime), no extranonce2. El bench con cache da ~1.67 µs/share (598 k shares/s).

### 2.3 Corridas de carga (20 s cada una, 12 cores, loopback)

`tests/loadgen.c` abre conexiones Stratum V1 reales, mina shares válidos y mide
la tasa y la latencia de punta a punta. El pool corre con template estático,
sin DB, vardiff y baneo deshabilitados, dificultad inicial 1e-9.

| Corrida | Tasa | CPU pool | Hilos pool | RSS | p50 / p99 |
|---|---|---|---|---|---|
| Antes, 72 conns | 3 547/s | 0.427 cores | 78 | 19.9 MB | 165 µs / 395 µs |
| **Después, 72 conns** | **3 546/s** | **0.190 cores** | **6** | **15.4 MB** | 1.02 ms / 2.07 ms |
| Antes, 288 conns | 28 433/s | 2.040 cores | 294 | 35.2 MB | 100 µs / 596 µs |
| Después, 288 conns | 28 717/s | 0.838 cores | 6 | 18.2 MB | 1.69 ms / 3.99 ms |
| Antes, 576 conns | 48 445/s | 3.551 cores | 582 | 55.9 MB | 348 µs / 38.1 ms |
| Después, 4 loops, 288 conns | 87 705/s | 2.921 cores | 9 | 18.5 MB | 2.83 ms / 7.55 ms |

En la tasa objetivo (3550 shares/s = 1 EH/s a diff 65536): **2.25× menos CPU,
13× menos hilos y 23% menos RSS**. Los hilos del pool nuevo son fijos (main,
loop(s) y los 4 workers de libmicrohttpd), no crecen con las conexiones. Las
corridas "antes" de alta tasa tienen errores de rate limit (6110 en la de 288
conns) porque el límite fijo de 100 msg/s se alcanza exactamente; el pool nuevo
lo hace configurable.

Saturación medida del loop nuevo: un loop sostiene ~35 200 shares/s (0.94
cores, p50 4.0 ms al llegar al límite,
`evidence/ehs/single-loop-saturation.json`); con 4 loops se midieron 87 700
shares/s con 2.9 cores. Equivale a ~9.9 EH/s y ~24.7 EH/s a diff 65536
respectivamente.

La latencia p50 sube en el modelo de loop único porque las sesiones se
atienden en serie (a 3550/s el loop usa 19% de un core). Sigue muy por debajo
del segundo, que es la escala a la que un share se vuelve stale. La p50 del
caso 72 conns varía entre ~0.4 y ~1.3 ms según la corrida (máquina compartida);
con `ioThreads: 4` a 50 000 shares/s la p50 fue 101 µs.

## 3. Diseño

### 3.1 Loop epoll edge-triggered (`src/eventloop.c`, `src/stratum.c`)

- `sp_ev_loop`: `epoll_create1` + `eventfd` para despertar el loop desde otros
  hilos. Batch de 256 eventos.
- El listener se registra `EPOLLIN|EPOLLET`; `loop_accept` hace `accept4`
  (`SOCK_NONBLOCK`) hasta `EAGAIN`.
- Cada sesión V1 vive en el loop: `EPOLLIN|EPOLLET|EPOLLRDHUP`, más `EPOLLOUT`
  solo cuando hay salida pendiente. La lectura drena hasta `EAGAIN` (obligatorio
  con ET).
- La salida nunca bloquea: `session_raw_write` agrega a un buffer por sesión
  (tope 64 KiB) y el loop lo vacía con `send` no bloqueante. El broadcast de
  jobs desde el hilo principal agrega y despierta el loop con el eventfd; solo
  el hilo del loop hace `epoll_ctl`/`send`.
- Timers (idle, slowloris, timeouts) se revisan una vez por segundo dentro del
  `epoll_wait` de 250 ms.
- Shutdown: `sp_pool_stop` marca `shutdown`, despierta cada loop, y el loop
  cierra sus sesiones (flush best-effort + unlink) antes de salir; después se
  hace `pthread_join`.
- `ioThreads > 1`: cada loop bindea su propio socket con `SO_REUSEPORT` y el
  kernel distribuye conexiones por 4-tupla. Medido en §2.3.

Esta arquitectura reduce el costo fijo por share (context switches, locks,
`poll` por sesión) y desacopla la cantidad de conexiones de la cantidad de
hilos. Para 1 EH/s a diff 65536 lo relevante es la tasa de shares, pero el
modelo de loop es el que permite atender granjas grandes sin cientos de hilos.

### 3.2 Validación

- `sp_sha256d` usa `SHA256()` one-shot de OpenSSL: mismo primitivo, sin
  allocar un `EVP_MD_CTX` por hash (3 hashes por share).
- Midstate de SHA256 por bloque de 64 B cacheado por sesión, clave
  (version, merkle root). El merkle root se cachea por (job seq, job id,
  extranonce2). Cache inválida = camino completo, nunca un resultado distinto
  (property test en `tests/prop_test.c` y test unitario cache-frío vs
  cache-caliente).
- `sp_difficulty_to_target`: `target = maxTarget/difficulty` se extrae
  exacto de la mantisa de 64 bits del `long double` (`frexpl` + colocación de
  bits) en vez de 32 iteraciones de `fmodl`/`floorl`. Verificado
  byte a byte contra la implementación vieja en 2 M de dificultades
  aleatorias + vectores fijos, y medido: 1 993 ns → ~74 ns por llamada.
- Duplicados: ver §2.2.

### 3.3 Sharding y contadores

- `ioThreads` reparte sesiones entre loops (un hilo por loop).
- Los contadores del pool (accepted/rejected/stale/low-diff/invalid/dups/
  blocks) son `_Atomic uint64_t`: un fetch_add relajado por share en vez de un
  mutex global. `stats_lock` queda solo para el anillo de muestras, mejor
  share y bloques.
- Sigue compartido: el set de duplicados (mutex global, ahora ~60 ns), la cola
  de DB y el job manager (rwlock, snapshot de 9.6 KB por share). A 83 k
  shares/s con 4 loops el pool usó 2.9 cores; si se necesita más, el próximo
  paso medible es shardear el set de duplicados por bucket (cada clave vive en
  un shard, la semántica se mantiene) y cachear snapshots por job seq.

### 3.4 Backpressure

- Buffer de salida por sesión acotado a 64 KiB. Un peer que no lee se
  desconecta al superarlo; se incrementa `slow_peer_drops` (atómico del pool) y se
  loguea un warning rate-limited (1/s). La memoria queda acotada por conexión
  y el loop nunca se bloquea.
- La cola de escritura de DB existente (`dbq.c`) mantiene su política de
  descarte con métricas (`dropped`, `failed`, latencias).
- `maxConnections`/`maxConnectionsPerIP` se aplican al aceptar, como antes.

### 3.5 Compatibilidad funcional

El cambio de I/O no toca la semántica del protocolo: subscribe/authorize/
configure/submit, `d=` manual, vardiff, extranonce, duplicados (ack sin doble
crédito), baneo, límites de línea y rate limit. La suite completa pasa
(§5), incluidos V1, V1+TLS, SV2, multi-puerto, API y DB.

### 3.6 Por qué TLS y SV2 siguen con hilo por conexión

- **TLS**: OpenSSL en modo no bloqueante exige manejar `WANT_READ/WANT_WRITE`
  en cada operación, incluyendo el handshake; integrarlo al loop es un state
  machine por sesión con su propio buffer de records. El tráfico de mineros
  TLS es una fracción del total y el costo por share es el mismo; se deja el
  camino actual, probado (`tls_test.py`), y no se mezcla con el rediseño.
- **SV2**: el framing binario y Noise ya corren en hilo propio con pocas
  conexiones por canal; la ganancia de meterlo al loop no se midió y no se
  afirma. El validador de shares es el mismo y sí se beneficia de midstate/
  merkle cache (canal SV2 con su propio `sp_share_cache`).

## 4. Generador de carga (`tests/loadgen.c`, `tests/load_test.py`)

- C, enlazado contra los objetos del propio pool (`crypto`, `share`): el
  target y el header que mina el generador son exactamente los del servidor.
- M conexiones reales: subscribe, authorize, espera notify + set_difficulty,
  y envía shares válidos a tasa agregada configurable (pacing absoluto por
  `nanosleep` sobre deadlines absolutos; una share outstanding por conexión).
- Por share: en2 único (id de conexión + secuencia), coinbase + merkle,
  búsqueda de nonce contra el target de la sesión, submit y espera de la
  respuesta con el mismo id (latencia medida ahí).
- Reporta shares/s reales, accepted/rejected/errors, p50/p99/max por
  histograma exacto de muestras (arreglo atómico, ordenado al final).
- El runner (`load_test.py`) levanta el pool con template estático, muestrea
  `/proc/<pid>/{stat,status}` (CPU, RSS, hilos) del pool y del generador,
  consulta `/api/stats` al final para cruzar `accepted`, y guarda JSON+log en
  `evidence/ehs/`.

Reproducción:

```
make load                     # 72 conns, 3550 shares/s, 60 s
make load LOAD_ARGS="--conns 144 --rate 50000 --duration 20 --rate-limit 100000 --io-threads 4 --tag 4loops"
```

## 5. Gates (este worktree)

| Gate | Resultado |
|---|---|
| `make` (`-Wall -Wextra -Werror`, release) | OK, sin warnings |
| `make test` | OK (unit, prop, dbq, V1, mock RPC, multipuerto, TLS, API, contrato API, SV2, interop, DGB paralelo, DB) |
| `make test-asan` | OK |
| `make tsan` | 0 races |
| `make fuzz` 100 000 | 0 crashes |
| Soak 60 s a 3550 shares/s (72 conns) | 212 982 shares aceptadas, 0 rechazadas, 0 errores, 0.215 cores, 6 hilos, 15.5 MB, p50 727 µs / p99 1.77 ms (`evidence/ehs/soak-3550-60s.json`) |
| Soak 60 s a 20 000 shares/s (72 conns) | 1 199 793 shares aceptadas, 0 rechazadas, 0 errores, 0.642 cores, 6 hilos, 15.4 MB, p50 279 µs / p99 776 µs (`evidence/ehs/soak-20000-60s.json`) |

En ambos soak el contador `accepted` del API coincide exactamente con las
respuestas `result:true` contadas por el generador.

## 6. Límites de lo demostrado (honestidad)

- No hay hardware de 1 EH/s: se demuestra la **tasa de shares** equivalente y
  el costo del pool, no la búsqueda de PoW del minero.
- Las mediciones son en un solo host por loopback (sin RTT de red) y con DB
  deshabilitada. La cola async de DB tiene su propia medición (RESULT.md); el
  modo síncrono de DB bloquearía el loop como antes bloqueaba la sesión.
- TLS y SV2 no se corrieron a esta tasa; su costo por share es el mismo camino
  de validación, pero el I/O sigue en hilo por conexión.
- El envío de un bloque (`submitblock` RPC) se hace en el hilo del loop y lo
  bloquea mientras dura el RPC. Es un evento raro (un bloque encontrado) y el
  timeout del RPC lo acota; si molesta, el próximo paso es derivarlo a un hilo
  con el snapshot del job.
- La dificultad 1e-9 del test hace que el target sea enorme; la comparación de
  target recorre unos bytes más con un target difícil. Impacto: nanosegundos.
- Extrapolación: la tasa por share medida se sostiene; lo que no se puede
  extrapolar es el comportamiento de red real (latencia, paquetes perdidos,
  mineros lentos) ni el hardware. Contra eso están el buffer acotado, el
  timeout de idle y el rate limit.
