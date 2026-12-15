# spiral-pool-c - diseño

Port de Spiral Pool (Go) a C puro. La arquitectura, el formato de config, el
schema de la base y el comportamiento del wire Stratum V1 se mantienen
equivalentes a los del pool Go; el lenguaje es lo único que cambia. Este
documento describe lo implementado y las desviaciones inevitables.

## 1. Arquitectura

Un proceso, varios hilos:

```
                    ┌─────────────────────────────────────────┐
  miner ── TCP/TLS ─┤ listener thread (uno por puerto stratum)  │
                    │        └─ thread por conexión            │
                    │             ├─ parser JSON (json-c)      │
                    │             ├─ job manager (rwlock)      │
                    │             ├─ validador de shares       │
                    │             └─ DB / API counters         │
                    ├─────────────────────────────────────────┤
  node  ── HTTP(S) ─┤ RPC client (getblocktemplate/submitblock)│
  node  ── ZMQ   ──┤ suscriptor hashblock → refresh de job     │
  panel ── HTTP  ──┤ libmicrohttpd (/api/...)                  │
                    └─────────────────────────────────────────┘
```

- **main**: parsea argumentos (`-config`), carga config, arranca un `sp_pool`
  por moneda habilitada, el API, los suscriptores ZMQ y espera señales
  (SIGINT/SIGTERM) para cerrar ordenadamente.
- **stratum.c**: listener no bloqueante por puerto; cada conexión aceptada
  corre en su propio hilo con límite `stratum.connection.maxConnections`.
  El estado compartido (registro de sesiones, stats, job actual) está protegido
  con mutex/rwlock.
- **job.c**: convierte el template del nodo (`getblocktemplate`) en un job
  Stratum (coinb1/coinb2, merkle, version, nbits, ntime, prevhash) y conserva
  el template para armar el bloque completo en `submitblock`.
- **share.c**: reconstruye coinbase → merkle → header 80B → SHA256d y decide
  accepted / stale / low-difficulty / invalid / duplicate.
- **rpc.c**: JSON-RPC 1.0 sobre HTTP/HTTPS con Basic auth, timeouts y
  reintentos de transporte.
- **db.c**: pool de conexiones libpq; INSERTs parametrizados (`PQexecParams`).
- **api.c**: libmicrohttpd; endpoints del backend Go y archivos estáticos del
  dashboard.
- **tls.c**: listener Stratum+SSL opcional con OpenSSL (cert/key del config).
- **zmq.c**: SUB `hashblock` por nodo; al recibir un bloque dispara refresh
  inmediato del job.

## 2. Configuración (YAML, libyaml)

Se parsea el mismo esqueleto que el pool Go (`version`, `global`, `database`,
`coins[]`) con un parser YAML propio sobre eventos de libyaml, con límites:
archivo ≤ 4 MiB, profundidad ≤ 32, ≤ 200 000 nodos, claves duplicadas
rechazadas, anchors/aliases no soportados.

Claves interpretadas (subconjunto; las demás se ignoran para poder apuntar el
binario a un config completo de Spiral):

| Sección | Claves |
|---|---|
| `global` | `log_level`, `log_format`, `api_enabled`, `api_port`, `api_bind_address`, `dashboard_dir` |
| `database` | `enabled`, `host`, `port`, `user`, `password`, `database`, `maxConnections` |
| `coins[]` | `symbol`, `pool_id`, `enabled`, `address`, `coinbase_text`, `coinbase_script_hex`*, `nodes[]` (`id`,`host`,`port`,`user`,`password`,`priority`,`weight`,`tls_verify`*,`zmq.enabled`,`zmq.endpoint`), `test_template`* |
| `coins[].stratum` | `port`, `port_tls`, `port_v2` (Stratum V2, ver §11), `extranonce2_size`*, `tls.cert_file/key_file/min_version`, `difficulty.initial/allowMinerOverride/varDiff.*`, `connection.maxConnections/timeout`, `banning.enabled/banDuration/invalidSharesThreshold`, `version_rolling.enabled/mask`, `job_rebroadcast` |

`*` = extensión de este port, no presente en el schema Go.

Validación estricta de valores: puertos 1-65535 y únicos, `pool_id`
`[A-Za-z_][A-Za-z0-9_]{0,62}` (se usa como nombre de tabla), dificultad finita
> 0, `extranonce2_size` 1-32, hex de template con longitud exacta, TLS con
cert+key cuando `port_tls > 0`, DB con host/user/database cuando está habilitada.

## 3. Wire Stratum V1

Formato: líneas JSON separadas por `\n`, máximo **16 KiB** por línea
(`SP_MAX_LINE`). Una línea más larga recibe error y la conexión se cierra.

| Mensaje | Formato |
|---|---|
| `mining.subscribe` | req `["user-agent"]` → `[[["mining.set_difficulty", subid],["mining.notify", subid]], extranonce1_hex, extranonce2_size]`; luego `set_difficulty` y `notify` |
| `mining.authorize` | req `["worker","password"]` → `true`; password con `d=<diff>` fija dificultad si `allowMinerOverride` |
| `mining.notify` | `[job_id, prevhash, coinb1, coinb2, [merkle...], version, nbits, ntime, clean]` (id `null`) |
| `mining.submit` | req `[worker, job_id, extranonce2, ntime, nonce(, version_bits)]` → `true` o `[code,"reason",null]` |
| `mining.configure` | negociación `version-rolling` con mask |
| `mining.suggest_difficulty` | ajuste manual acotado por min/max |

Extranonce1: 4 bytes, contador global del proceso (único entre puertos).
Extranonce2: tamaño configurable (default 8). Dificultad por sesión con
`set_difficulty`; vardiff por sesión con EMA, límites min/max y prioridad de la dificultad manual (ver §12).

Códigos de error de submit: 20 invalid, 21 job not found/stale, 22 duplicate,
23 low difficulty, 24 unauthorized. Errores JSON-RPC: -32700 parse,
-32600 invalid request, -32601 method not found, -32602 invalid params.

## 4. Validación de share (misma semántica que el validador Go)

1. `coinbase = coinb1 || extranonce1 || extranonce2 || coinb2` (límite 4096 B).
2. `merkle = SHA256d(coinbase)`; por cada branch:
   `merkle = SHA256d(merkle || branch)` (branches en orden interno, 32 B).
3. Header: `version` LE, `prevhash` convertido, `merkle`, `ntime` LE,
   `nbits` LE, `nonce` LE (80 B).
4. `hash = SHA256d(header)`; se interpreta como entero big-endian
   (bytes invertidos).
5. `ntime` aceptado en `[job.ntime, job.ntime + 7200]`.
6. Target de share desde la dificultad de sesión (`maxTarget / diff`,
   maxTarget = `0xFFFF << 208`); target de red desde `nBits`.
7. Acepta si `hash ≤ shareTarget` o `hash ≤ networkTarget`; si cumple el target
   de red se marca bloque y se envía con `submitblock`.
8. Duplicados: ring de 64 claves SHA256d por sesión.

Conversión de prevhash (idéntica al Go): el nodo entrega hash en orden de
display; el wire Stratum usa los 8 grupos de 4 bytes en orden inverso; el
header usa bswap32 por grupo (equivalente a invertir todos los bytes del
display).

## 5. Límites y seguridad

- Línea de red: 16 KiB estricto, buffer fijo por sesión, rechazo al exceder.
- JSON: json-c en modo strict, profundidad por defecto de json-c (32).
- Conexiones: `maxConnections` por moneda (1-65535, cap práctico del proceso).
- Rate limit: 100 mensajes/segundo por sesión; baneo temporal de IP al superar
  `invalidSharesThreshold` si `banning.enabled` (tabla de 256 IPs).
- Buffers acotados en todo el camino: coinbase 4096 B, 32 branches, en2 32 B,
  worker 128 B, línea 16 KiB.
- Sin `strcpy`/`strcat`/`sprintf`/`gets`: solo `snprintf`, `memcpy` con
  longitudes calculadas y verificadas.
- Retornos de sockets, malloc, OpenSSL, libpq, libyaml y json-c chequeados en
  los caminos críticos.
- Link a `-lssl -lcrypto -lyaml -ljson-c -lpq -lmicrohttpd -lzmq -lpthread -lm`.

## 6. Base de datos (mismo schema que Spiral)

Tablas: `shares_<pool_id>`, `blocks_<pool_id>`, `miners`, `poolstats`
(columnas tomadas de `migrate.go`/`migrate_v2.go` del Go). Se detecta si existe
la columna `coin` (V2) y se reintenta el INSERT sin ella para schemas V1.
Los nombres de tabla se validan como identificadores y todos los valores van
como parámetros `$n`. Si la DB no está disponible, el pool sigue operando
(log de warning) y los contadores quedan en memoria.

Escritura asíncrona en batch (`database.async`, default on): un hilo escritor
propio consume una cola acotada MPSC (`src/dbq.c`) y persiste lotes de hasta
`batchSize` operaciones (o `batchMs` de espera) en una sola transacción; las
shares de un mismo pool van en un INSERT multi-fila con `PQexecParams`. La
cola nunca bloquea al hilo de sesión: si está llena, la operación se descarta y
se cuenta/loguea (`dropped`), porque shares y poolstats son historial y
estadística, no balances (en modo SOLO el coinbase paga directo al minero). Los
bloques encontrados NO se encolan: se persisten de forma síncrona. Un apagado
limpio (SIGTERM/SIGINT) drena la cola antes de cerrar; un crash abrupto puede
perder el último lote. Métricas en `sp_db_metrics` (encoladas, escritas,
descartadas, fallidas, lotes, tamaño máximo, latencia de drenado).

## 7. HTTP API (mismos campos que el backend Go)

- `GET /api/pools` → `{software, version, pools:[{id, coin:{type,algorithm}, ports:{stratum}, poolStats:{connectedMiners, poolHashrate, poolHashrateFormatted, sharesPerSecond, networkDifficulty, networkHashrate, blockHeight, blocksFound, blockReward, poolEffort, acceptedShares, rejectedShares, bestShareDiff}, address, paymentProcessing}]}`
- `GET /api/pools/<id>` y `/stats`, `/network`, `/connections`, `/miners`, `/blocks`
- `GET /health`
- Alias agregados: `/api/stats`, `/api/users`, `/api/blocks`, `/api/pool`
- Archivos estáticos del `dashboard_dir` (path sanitizado, sin `..`).

Hashrate y shares/seg son estimaciones (shares aceptadas / uptime ×
dificultad × 2^32); el vardiff simple ajusta la dificultad por sesión, pero no hay medición real de hashrate por minero.

## 8. TLS y ZMQ

- TLS: listener Stratum+SSL con OpenSSL; cert/key del config; mínimo TLS 1.2
  (o 1.3). Probado con certificado autofirmado.
- ZMQ: SUB a `hashblock`; al recibir dispara `sp_pool_refresh_job`. Un hilo por
  endpoint; se apaga con linger 0.

## 9. Tests y fuzz

- `tests/unit.c`: vectores fijos de SHA256d, hex, target compacto, merkle,
  coinbase, header, prevhash, config YAML y validación de shares.
- `tests/client_test.py`: servidor real + cliente Stratum; mina share de baja
  dificultad, aceptación, duplicado 22, baja dificultad 23, en2 inválido 20,
  job desconocido 21, JSON inválido -32700, línea > 16 KiB.
- `tests/rpc_mock_test.py`: nodo JSON-RPC simulado; flujo GBT → job → share →
  `submitblock`, verificando header, coinbase y tx en el bloque enviado.
- `tests/multiport_test.py`: dos monedas en dos puertos con jobs aislados.
- `tests/db_test.sh`: cluster PostgreSQL efímero en /tmp (nunca la DB de
  producción) y verificación de filas insertadas.
- Fuzz: modo `--fuzz N` del binario; alimenta bytes aleatorios, mutaciones del
  corpus y líneas sobredimensionadas a través del mismo parser de sesión.
  Compilado con ASan/UBSan; `make fuzz` corre 100 000 iteraciones.

## 10. Desviaciones y piezas no completadas

Ver la tabla de RESULT.md. Resumen: Stratum V2 está implementado (handshake
Noise NX, canales standard/extended, shares; la interop real con mineros SV2 no
se probó), pero faltan smart multi-port routing, failover multi-nodo y group
channels;
`shareTarget` usa precisión `long double` en vez de big.Float.

## 11. Stratum V2 (SV2)

Implementado en `sv2_encoding.c`, `sv2_noise.c` y `sv2_session.c`, con el mismo
modelo de sesión que el resto del pool: un hilo por conexión aceptada en
`stratum.port_v2` (6333+), contabilizado por el mismo registro de sesiones.

- **Framing**: header de 6 bytes (extension U16 LE con bit de canal, msg type U8,
  longitud U24 LE), payload máximo 1 MiB. Todos los campos SV2 se codifican
  little-endian con longitudes prefijadas y límites estrictos (B0_255, B0_32,
  B0_64K, SEQ0_255, OPTION[U32]).
- **Handshake**: Noise NX `Noise_NX_Secp256k1+EllSwift_ChaChaPoly_SHA256`, dos
  mensajes (acto 1 del minero, acto 2 del pool con clave estática cifrada y
  certificado firmado por la authority key). ChaCha20-Poly1305 con nonce
  4 ceros + contador U64 LE; SHA-256/HMAC para el estado simétrico.
  ElligatorSwift se implementó con aritmética de campo sobre OpenSSL BIGNUM
  (verificada contra vectores BIP324), ECDH x-only con libsecp256k1 y
  certificado BIP340 con el módulo schnorrsig.
- **Mensajes**: SetupConnection(+Success/Error), OpenStandard/ExtendedMiningChannel
  (+Success/Error), NewMiningJob, NewExtendedMiningJob, SetNewPrevHash,
  SubmitSharesStandard/Extended (+Success/Error), SetTarget, SetCustomTarget,
  UpdateChannel(+Error), CloseChannel, SetExtranoncePrefix.
- **Canales**: estándar (prefix de 12 bytes fijo: extranonce1 4 + extranonce2 8,
  el pool entrega el merkle root ya calculado) y extendido (prefix de 4 bytes,
  el minero controla 8 bytes de extranonce y arma la coinbase con
  coinbase_prefix/suffix + merkle path). Máximo 10 canales por sesión y 32 jobs
  por canal; los shares se validan con el mismo `share.c` que V1.
- **Dificultad**: la del canal sale de `stratum.difficulty.initial`, ajustada
  hacia abajo si el `max_target` declarado por el minero es más exigente;
  `SetCustomTarget` (0x1e) se honra si `allowMinerOverride`, clamp [0.001, 1e9].
- **Claves**: `global.stratum_v2_key_dir` con `authority.key` y `static.key`
  (hex de 32 bytes, modo 0600, se crean si faltan).
- **Dependencias**: libsodium (siempre), libsecp256k1 (handshake). Sin
  libsecp256k1 el binario compila con `#ifdef HAVE_SECP256K1`, pero el handshake
  queda detrás del flag con un stub documentado (no es interoperable).

## 12. Vardiff

`src/vardiff.c` mantiene por sesión/canal una EMA de los intervalos entre
shares aceptadas. Cuando el intervalo estimado difiere de `varDiff.targetTime`,
la dificultad se multiplica por `clamp(target/EMA, 0.5, 2.0)` y se acota a
`[minDiff, maxDiff]`. Solo evalúa tras 4 shares y un período target de
historia, y como máximo cada `retargetTime`. Una dificultad manual (`d=` en el
password, `suggest_difficulty`, `SetCustomTarget`) desactiva el ajuste para esa
sesión. El cambio se envía con `mining.set_difficulty` (V1) o `SetTarget` + job
(SV2) únicamente si el valor cambió.
