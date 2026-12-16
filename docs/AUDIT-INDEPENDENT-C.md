# Auditoría independiente C/3 — corrección de protocolo y consenso

- **Proyecto**: `spiral-pool-c` (repo Fixed-Pool-C), C puro, en producción.
- **Base auditada**: `f649fa283ed941462c8973bd223fb83f27e84e47` ("Scale to EH/s
  share rates: epoll event loop, midstate caching, sharded counters, load
  generator"), HEAD del worktree.
- **Worktree**: `/tmp/opencode/audit-ind-C` (`git worktree add ... HEAD`,
  detached). No se tocó el árbol compartido ni los procesos de producción.
- **Revisión**: independiente. No se usaron conclusiones de los informes
  previos: se releyó el código y se re-ejecutaron los reproducers propios.
- **Enfoque**: corrección funcional y de protocolo (Stratum V1, SV2/Noise,
  consenso/armado de bloques) y código mal implementado (APIs mal usadas,
  retornos ignorados, errores silenciados, duplicación divergente, contratos y
  casos borde). No es una auditoría de seguridad de memoria.
- **Método**: lectura completa de `stratum.c`, `job.c`, `share.c`, `crypto.c`,
  `sv2_noise.c`, `sv2_session.c`, `sv2_encoding.c`, `vardiff.c`,
  `eventloop.c`, `rpc.c`, `main.c`, `log.c`, `tls.c`, más las partes de
  `api.c`/`config.c`/headers que usa ese camino; contraste con el Go de
  referencia (`/tmp/spiral/Spiral-Pool-main/src/stratum`); reproducers
  propios compilados contra los objetos release; nodo real en regtest;
  gates estándar.

Convención: **hecho** = verificado leyendo el código o con un reproducer que
corre; **inferencia** = deducción razonada sin test directo; **opinión** =
juicio profesional. Este informe no afirma que el código esté libre de bugs:
lista lo hallado y lo verificado.

## 1. Resumen ejecutivo

El camino de protocolo y consenso es, en lo esencial, correcto: el formato
del wire V1 coincide con el Go de referencia (incluido el orden de palabras
del `prevhash` y el orden de las ramas merkle), el armado de bloques quedó
validado contra un nodo real (Bitcoin Core 28.1.0 en regtest aceptó dos
bloques del pool, uno con coinbase witness), y el handshake Noise y el
enrutado de mensajes SV2 coinciden mensaje a mensaje con el Go.

Lo hallado, en orden de gravedad:

- **AG-03 REAL (MEDIA)**: el anillo de 8192 muestras trunca las ventanas de
  1/5/15 min; a 3550 shares/s cubre 2.31 s. Reproducido: 20 000 muestras
  registradas → `n1 = n5 = n15 = 8192`.
- **AG-01 REAL (MEDIA, raro de disparar)**: la caché de midstate no incluye el
  `prevhash` en la clave. Reproducido de forma independiente: con un job B de
  distinto `id`/`seq`, mismo merkle y versión, pero distinto `prevhash`, la
  validación cacheada devuelve un hash distinto de la validación fría.
- **AG-02 REAL (MEDIA)**: UAF de `s->ip` en el log del listener tras
  `pthread_create` detached.
- **Un bug propio corregido (C-05/SUB)**: `submitblock` con
  `"inconclusive-not-best-prevblk"` (string que el binario de Bitcoin Core
  contiene) se clasificaba como fallo de envío; el Go lo trata como
  inconcluso. Parcheado con test.
- **Brechas propias menores**: estimación de hashrate del API con la
  dificultad inicial (C-01), respuesta BIP310 incompleta (C-02), falta
  `mining.ping` (C-03), `min-bit-count` fijo en 2 (C-04), extranonces SV2
  fijos en 4+8 independientes de `extranonce2_size` (C-06). C-02/C-03/C-04/C-06
  van corregidas en el patch adjunto.
- **AG-06..AG-17**: todas REAL, ninguna falsa. Varias son INFO/contrato o
  límites de escala más que bugs (AG-13, AG-14, AG-15, AG-16).

## 2. Veredicto independiente de AG-01/AG-03/AG-06..AG-17

| ID | Veredicto | Evidencia independiente | Comentario |
|---|---|---|---|
| AG-01 | **REAL** (MEDIA, raro) | `src/share.c:145-146` (check), `:152-158` (fill); reproducer propio (§4.3) | No hace falta mismo `id`/`seq`: la caché de merkle sí los incluye (`share.c:115-117`) pero la de midstate no. Basta un job nuevo con igual `version` y `merkle root` y distinto `prevhash` (reorg a la misma altura con mismo set de txs y misma recompensa). El efecto es aceptar una share con un hash que el minero no produjo. |
| AG-03 | **REAL** (MEDIA) | `src/stratum.h:25`, `src/stratum.c:800-818`, `src/api.c:361-368` y `:2419-2447`; reproducer propio (§4.4) | A 3550 shares/s el anillo cubre 8192/3550 = 2.31 s: subestima 26× la ventana de 1 min y 390× la de 15 min. Afecta sólo panel/estadísticas (y `best_share`/`pool_diff` de la ventana); los contadores atómicos y el vardiff no usan el anillo. |
| AG-04 | **REAL** (BAJA) | `src/stratum.c:1655` (lectura sin lock) vs `:596` y `:1997` (escrituras bajo `sessions_lock`) | Data race formal entre el loop V1 y los hilos TLS/SV2 o entre loops. |
| AG-05 | **REAL** (BAJA) | `src/stratum.c:543` (lee `ban_count` fuera del lock) vs `:566` (escritura bajo lock) | Pre-existente; impacto práctico mínimo en x86-64. |
| AG-06 | **REAL** (BAJA) | `src/stratum.c:1070-1073`; `src/config.c:657`; `config/config.example.yaml:13`; `tests/load_test.py:158`; `src/log.c:198-208` | Hecho: una línea INFO por share con mutex global y `fflush`. Impacto en throughput = inferencia (no medido acá). En SV2 es peor: `sv2_session.c:278` (log INFO por cada mensaje enviado), `:745` (share aceptada) y `:1119` (cada mensaje recibido). |
| AG-07 | **REAL** (BAJA) | `docs/DESIGN.md:12-18` (diagrama hilo por conexión) y `:110-121`; `docs/EHS-DESIGN.md:140-144`; `grep midstate tests/*.c` = 0 en HEAD, 29 en `patches/epoll-ehs.patch` | Documentación desactualizada respecto del HEAD. |
| AG-08 | **REAL** (BAJA) | Único test que menciona `ioThreads`: `tests/load_test.py:72` (no está en `make test`). `grep slow_peer tests/` = 0. El fuzz (`sp_stratum_fuzz`, `stratum.c:2626`) usa una sesión falsa con `fd=-1`: no ejercita el event loop. | Huecos de cobertura confirmados. |
| AG-09 | **REAL** (INFO) | `src/stratum.c:1500` (publica en `pool->sessions`) vs `:1639-1647` (`s->loop`/watch después) | Hoy seguro sólo porque `subscribed` se pone después en el hilo del loop (release/acquire); es un contrato frágil, no un bug activo. |
| AG-10 | **REAL** (INFO) | `unlinked`: `:96`, `:598`, `:1994`; `loop.idx`: `:112`, `:2151`; `loop.session_count`: `:109`, `:1570-1571`, `:1647`; `slow_peer_drops`: `:125`, `:252`, sin aparición en `api.c` | Campos mantenidos sin lectores. Agregado propio: `sp_vardiff_set_difficulty` (`vardiff.c:25`) tampoco tiene llamadores. |
| AG-11 | **REAL** (INFO) | `src/crypto.c:35-47` | `SHA256_CTX` se escribe a través de `uint64_t opaque[16]`; el `_Static_assert` verifica tamaño, no tipo efectivo. Funciona en gcc/x86-64; UB formal de aliasing. |
| AG-12 | **REAL** (INFO) | `src/stratum.c:2012` (`memset` del pool), `:1467` (`calloc` de la sesión) | `_Atomic` sin `atomic_init`; aceptado por gcc, no garantizado por C11. |
| AG-13 | **REAL, sin impacto práctico** (INFO) | `src/stratum.c:385-389` (acepta `len <= 65536`) vs `:200-201` (tope 64 KiB del pending + `\n`) | Sólo sesiones del loop V1. El mensaje más grande que el pool puede emitir ronda los ~6 KiB (`SP_MAX_CB1/CB2` = 1024 → 2048 hex c/u, `SP_MAX_MERKLE` = 32 → 2080 hex de ramas; `config.h:13-14`, `crypto.h:12`), así que el borde de 65536 no es alcanzable hoy. |
| AG-14 | **REAL** (INFO; límite de escala) | `src/stratum.c:1610-1656` (accept en el hilo del loop) y `:1980-2004` (scan O(n) bajo lock + `calloc` por conexión) | No es bug; es el costo por conexión aceptada. |
| AG-15 | **REAL** (INFO; límite de escala) | `src/stratum.c:2360-2396` (broadcast) y `:435-468` (`send_notify` serializa por sesión) | O(N) JSON por job; no bug. |
| AG-16 | **REAL** (INFO; contrato) | `src/stratum.c:2296-2331` libera `v1_loops` (`:2323`) sin chequear que los loops fueron joineados; el único llamador (`main.c:247-265`) respeta `sp_pool_stop` antes. | Contrato no documentado en el prototipo (`stratum.h:161` sí dice `stop` antes de `destroy`). |
| AG-17 | **REAL** (BAJA) | `src/stratum.c:1619-1633`: sólo `EMFILE/ENFILE/ENOBUFS/ENOMEM` arman reintento; p.ej. `ECONNABORTED`/`EPROTO` salen del loop con `accept_retry = 0` | Con ET no hay re-entrega por nivel: el backlog pendiente espera a la próxima conexión o al próximo edge. Impacto: demora de aceptación, no pérdida. |

Ninguna de AG-06..AG-17 resultó exagerada ni falsa. Las que son INFO lo son por
naturaleza (contrato, escala o borde inalcanzable), no porque el análisis
previo haya errado.

## 3. Hallazgos propios (C-xx)

Severidad con la escala del proyecto: ALTA = consenso/corrupción; MEDIA =
share/bloque válido perdido, aceptación indebida o disponibilidad; BAJA =
borde/hardening; INFO = observación.

| ID | Hallazgo | Sev | Estado |
|---|---|---|---|
| C-01 | `poolHashrate` del API (y del poolstats a DB) se estima con `difficulty.initial` en vez de la dificultad efectiva de las shares | BAJA | ABIERTO |
| C-02 | `mining.configure` no responde a cada extensión pedida (BIP310); el Go responde `true/false` por cada una | BAJA | **CORREGIDO** (patch) |
| C-03 | `mining.ping` no implementado (el Go responde `"pong"`) | BAJA | **CORREGIDO** (patch) |
| C-04 | `version-rolling.min-bit-count` fijo en 2 aunque el mask efectivo tenga menos (o más) bits | INFO | **CORREGIDO** (patch) |
| C-05 | `submitblock` con `"inconclusive-not-best-prevblk"` se clasifica como fallo de envío (el Go lo trata inconcluso) | BAJA | **CORREGIDO** (patch + test) |
| C-06 | Las extranonces SV2 están fijas en 4+8 y no derivan de `extranonce2_size`; con `port_v2` y otro tamaño se arma una coinbase malformada | BAJA | **MITIGADO** (validación de config en el patch) |
| C-07 | FSM V1 más laxa que el Go: acepta `authorize` antes de `subscribe`, permite re-autorizar, y `submit` sin subscribe devuelve 24 en vez de 25 | INFO | ABIERTO |
| C-08 | Falta el rechazo del Go de `extranonce2` en el último 1/256 del rango (anti manipulación del nonce space) | INFO | ABIERTO |
| C-09 | `version_bits` con longitud ≠ 8: el C responde error 20; el Go lo ignora en silencio | INFO | ABIERTO |
| C-10 | El harness diferencial normaliza `coinb1` (inserta el push `0x0c`) antes de comparar con el Go | INFO | ABIERTO (documentado) |
| C-11 | El vardiff C es una reimplementación simplificada del motor Go (EMA, factor 0.5–2, sin banda muerta) | INFO | ABIERTO |
| C-12 | `sp_job_manager_refresh` considera "sin cambios" si coinciden altura/prevhash/version/nbits: no toma txs, fees ni ntime nuevos hasta el próximo bloque | INFO | ABIERTO |
| C-13 | `sp_difficulty_to_target` no es bit-exacto contra la división `big.Float` del Go para dificultades no potencia de 2 | INFO | ABIERTO |

### 3.1 C-01 (BAJA) — Hashrate del API con la dificultad inicial

Hecho. `src/api.c:97-110`:

```c
static double pool_hashrate_estimate(...)
{
    double sps = pool_shares_per_second(pool, st);
    double diff = pool->coin->initial_difficulty > 0 ? pool->coin->initial_difficulty : 1.0;
    return sps * diff * 4294967296.0;
}
```

y la misma fórmula en `src/main.c:220-230` para `sp_db_record_poolstats`. La
config de ejemplo arranca en `initial: 0.001` con vardiff hasta `1e6`
(`config/config.example.yaml`), así que la estimación se aparta de la real por
el cociente dificultad efectiva/inicial (hasta ~10^9×). El Go calcula el
hashrate desde la suma de dificultades de las shares en ventana de 30 min
(`coinpool.go:2739-2938`), no desde la dificultad inicial.

Inferencia: sólo afecta el panel y la métrica persistida; no la minería, la
validación ni el vardiff.

### 3.2 C-02 (BAJA) — BIP310: respuesta incompleta de `mining.configure`

Hecho, verificado en vivo. BIP310 exige una clave por cada extensión pedida.
En HEAD, `handle_configure` (`src/stratum.c:1154-1242`) sólo agrega
`version-rolling`; con `["version-rolling","minimum-difficulty","subscribe-extranonce"]`
responde `{"version-rolling":...}` y omite las otras dos. El Go responde
`result["minimum-difficulty"] = true`, `result["subscribe-extranonce"] = true`
y `false` para desconocidas (`handler.go:655-706`). Un minero que espera la
respuesta de una extensión puede quedar esperando o deshabilitarla por error.

Corregido en el patch: se responde por cada extensión (true sólo para
`subscribe-extranonce`, false para el resto) y `min-bit-count` pasa a ser el
popcount real del mask efectivo (C-04).

### 3.3 C-03 (BAJA) — `mining.ping`

Hecho, verificado en vivo: HEAD responde `[-32601,"Method not found"]`; el Go
devuelve `"pong"` (`handler.go:730-732`). Es un keepalive que usan algunos
firmwares; el error no cierra la conexión, pero rompe el contrato. Corregido en
el patch.

### 3.4 C-05 (BAJA) — `submitblock` "inconclusive-not-best-prevblk"

Hecho. `sp_submitblock_result` (`src/job.c:1162-1175`) comparaba por igualdad
exacta `"inconclusive"`. El binario de Bitcoin Core 28.1 contiene el string
`inconclusive-not-best-prevblk`, que corresponde a un bloque **válido** que no
quedó en la cadena activa; el C lo mapeaba a `SP_SUBMIT_ERROR` y lo registraba
como fallo (`stratum.c:1126-1149`). El Go usa `strings.Contains(errLower,
"inconclusive") && !strings.Contains(..., "duplicate")` (`pool.go:4838-4848`).
Corregido con la misma semántica y un CHECK nuevo en
`tests/unit.c::test_submitblock_result`.

### 3.5 C-06 (BAJA) — Extranonces SV2 fijas vs `extranonce2_size`

Hecho. `sv2_session.c:26-28` define `SP_SV2_STD_EXTRANONCE 12`,
`SP_SV2_EXT_EXTRANONCE 8`, `SP_SV2_EN1_SIZE 4`; los canales standard usan
prefijo de 12 bytes y los extended 4 + 8 (`:513-521`, `:629-636`), y la
validación pasa `en2_len` de 8 (`:674-678`). En cambio `job.c:990-997` y
`:1033` dimensionan el scriptSig de la coinbase con `4 + coin->extranonce2_size`
(config acepta 1..32, `config.c:1082`). Con `extranonce2_size != 8` y SV2
habilitado: el largo declarado en el scriptSig no coincide con los bytes que se
insertan; las shares se validan igual (minero y pool hashean lo mismo) pero el
bloque reconstruido en `submitblock` es inválido → bloque perdido. El Go usa
`extendedExtranonceSize = extranoncePrefixSize - extranonce1Size` derivado de
la config real, no una constante.

Mitigado en el patch con validación de config (rechaza `port_v2` si
`extranonce2_size != 8`), que es lo mínimo seguro sin reescribir el layout
variable. La corrección completa sería derivar los tamaños de
`coin->extranonce2_size` y agrandar el prefijo standard a 4+N.

### 3.6 C-10 (INFO) — El diferencial normaliza la coinbase del Go

Hecho. El C termina el scriptSig de `coinb1` con un push para las extranonces
(`job.c:996`), mientras que el Go las concatena crudas (`manager.go:1244-1250`).
Ambos formatos son válidos por consenso (BIP34 sólo exige el prefijo de
altura). El harness Go del repo inserta el push antes de comparar
(`tests/go_diff/cmd/diffharness/main.go:133-143`), así que `make diff` NO es una
comparación byte a byte de `coinb1`: valida el resto del pipeline (merkle,
header, witness, bloque) sobre inputs normalizados. No es un bug; es una
advertencia de alcance del gate.

### 3.7 C-11 (INFO) — Vardiff distinto del Go

Hecho. El Go retargetea por intervalo (shares desde el último retarget,
`actualTime = elapsed/shares`, factor `target/actualTime` clampeado a
`[0.75, 4]`, con banda muerta de ±50 %) (`vardiff.go:185-290`). El C usa una EMA
de intervalos entre shares (`alpha 0.3`), factor clampeado a `[0.5, 2]`,
mínimo 4 shares y una ventana de warm-up (`vardiff.c:6-103`,
`vardiff.h:6-10`). Mismo objetivo, dinámica distinta; no es un bug de
correctitud, pero conviene que DESIGN diga que es una aproximación, no el
mismo motor.

### 3.8 C-12 (INFO) — Plantilla "sin cambios" sin mirar txs/fees

Hecho. `sp_job_manager_refresh` (`job.c:1136-1155`) compara sólo
`height/prevhash/version/nbits`; si el set de transacciones o el
`coinbasevalue` cambian con el mismo prevhash, se conserva el job viejo y se
sigue minando la plantilla anterior (válida, pero sin las fees nuevas) hasta el
próximo bloque o el próximo cambio de prevhash. `main.c:204-206` lo re-consulta
cada `job_rebroadcast_s`. Se relaciona con el residual S1-06 (bloque perdido si
la plantilla vieja dejó de ser válida).

### 3.9 C-13 (INFO) — Precisión de `sp_difficulty_to_target`

Hecho, medido por mí: contra la división exacta en racionales (Python
`Fraction`, mismo `maxTarget = 65535·2^208`), con `1, 2, 0.5, 65536` el
resultado es exacto; con `0.001, 1e9, 1e-9, 0.1, 3.7, 123456.789` la diferencia
relativa es ≤ 4.6e-20 (≈2^-64, el significando del `long double`). El Go usa
`big.Float` a 256 bits. La probabilidad de que un hash caiga exactamente en esa
franja es ~2^-64: sin efecto práctico, pero no es bit-exacto.

## 4. Detalle por área

### 4.1 Stratum V1

Leído completo: `stratum.c:681-1416` (subscribe/authorize/submit/configure/
suggest/keepalive/rate-limit), `share.c`, `vardiff.c`.

Hecho, verificado en vivo con el pool estático (`config/test-static.yaml`,
puerto 23451, API deshabilitada):

- `mining.subscribe` → `[[["mining.set_difficulty",<subid>],["mining.notify",<subid>]],
  <en1>, <en2_size>]`, seguido de `mining.set_difficulty` y `mining.notify` con
  `clean_jobs=true`. El formato coincide con el Go (`handler.go:194-223`).
- `mining.notify` lleva los 9 parámetros en orden, `version/nbits/ntime` como
  hex de 8 caracteres, `prevhash` con el orden de palabras del Go
  (`manager.go:1612` + bswap por palabra = reversión total de bytes;
  `crypto.c:290-307`).
- Share aceptada, share duplicada (ack `true` + notify, sin acreditar; log
  `share duplicate ... (acked, not credited)`) y rechazos 21/23/24 y errores
  20 por ntime fuera de ±7200 s o version bits fuera del mask: todos
  observados en vivo.
- `ntime`: el corte en `0xF0000000` y la ventana ±7200 s son idénticos al Go
  (`share.c:212-219` vs `validator.go:850-884`).
- `version = job->version | (version_bits & mask)`: misma semántica OR que el
  Go (`share.c:247-257` vs `validator.go:530-545`); el mask se angosta quitando
  los bits ya fijados por el daemon, igual que el Go (`stratum.c:1211-1235` vs
  `handler.go:672-687`).
- Líneas vacías como keepalive se ignoran (`stratum.c:1393-1399`); línea >16
  KiB cierra; rate limit 100 msg/s por sesión (configurable) cierra con error.

Divergencias con el Go (C-07/C-08/C-09): el C es más laxo en la FSM, no valida
el rango alto de `extranonce2` y es más estricto con `version_bits` de longitud
inválida. Ninguna produce shares inválidas aceptadas.

Nota de escala: el default `rateLimit=100` corta una sesión a 100 msg/s; a
diff 65536 eso es ~28.6 PH/s por conexión (`stratum.c:1327-1343`). Un ASIC
moderno a dificultad baja puede superarlo; es configurable, pero el default
merece revisarse para hardware grande (opinión).

### 4.2 Stratum V2 / Noise

Leído completo: `sv2_noise.c`, `sv2_session.c`, `sv2_encoding.c`.

Hecho, contrastado con el Go (`internal/stratum/v2/noise.go`, `server.go`,
`encoding.go`, `types.go`):

- Nombre de protocolo, `h = SHA256(protocol_name)` + prologue vacío, `MixKey`
  (HKDF de dos salidas), `Split` (una sola HKDF), nonce `0000 || counter LE64`,
  partición de frames en bloques de 65519 bytes: idénticos
  (`sv2_noise.c:185-275`, `:1561-1664`).
- Orden del tagged hash de ElligatorSwift: `initiating ? (ours,theirs) :
  (theirs,ours)` coincide con `ellswift.go:242-250`.
- Certificado: `SHA256(version LE16 || valid_from LE32 || not_after LE32 ||
  static_x)` firmado BIP340 por la authority key; idéntico a
  `noise.go:262-306`.
- Authority token: base58check de `0x01 0x00 || x-only`, idéntico a
  `keys.go:89-117`.
- Prefijos de extranonce: standard `0x80 || tag[3] || counter BE64` (12 B),
  extended `0xC0000000|counter` (4 B): idénticos a `server.go:1311-1330`.
- Orden de jobs: `NewMiningJob` primero y, si cambió el prevhash,
  `SetNewPrevHash` después (el job es "futuro" hasta el segundo): idéntico a
  `server.go:1240-1275`. `prev_hash` se envía en formato header
  (`sv2_session.c:370`), igual que `headerPrevHash`.
- SetupConnection: protocolo/versión/flags y `Success(version=2, flags=0)`
  iguales (`sv2_session.c:948-991` vs `server.go:539-586`).
- Open channel: límite de canales, `min_extranonce_size`, clamp al
  `max_target` del minero, `Open*ChannelSuccess` con target U256 LE: iguales
  (`sv2_session.c:441-556` vs `server.go:616-790`).
- Submit: longitud de extranonce por tipo de canal, target por job (snapshot),
  chequeo de versión no rolable, `SubmitSharesSuccess` con `new_shares_sum`:
  equivalente a `server.go:813-960`.
- `SetCustomTarget`, `UpdateChannel`, `CloseChannel`, jobs por canal con
  evicción: implementados como en el Go.

El act3 opcional del handshake NX (que el Go no hace) sólo está validado
contra el cliente de test del propio repo; ver §6.

### 4.3 Consenso y armado de bloques

Leído completo: `job.c`, `crypto.c`, `share.c`; GBT, coinbase, merkle,
witness, header, `submitblock`.

Hecho, verificado contra nodo real (Bitcoin Core 28.1.0, regtest, datadir
`/tmp/opencode/btc-core-audit`): con una config BTC apuntando al nodo, el pool
aceptó shares y envió bloques a las alturas **1**, **22** y **124**, y el nodo
los conectó (`getblockcount` 0→1, 21→22 y 123→124). El bloque 124 se minó con
una transacción real en el mempool (una rama merkle y un wtxid no-coinbase en el
witness root): Core lo aceptó, así que la rama merkle, el witness commitment y
la serialización witness cuadran con su propia validación. Eso valida de punta
a punta:

- BIP34 con `OP_1` (altura 1) y con data push de 1 byte (altura 22,
  `0x16`): el nodo compara el prefijo exacto de `CScript() << height` y lo
  aceptó. `sp_script_num_push` (`crypto.c:369-404`) coincide con el `encodeHeight`
  del Go (`manager.go:1962-1988`).
- Witness commitment: el template de Core trae `default_witness_commitment`;
  el pool lo incluyó y serializó la coinbase con marker/flag y el witness
  reserved value de 32 ceros (`crypto.c:340-367`); Core validó el bloque
  segwit (si el commitment o el wtxid no cuadraran, lo habría rechazado).
- Merkle root y header: `prevhash` de display → wire Stratum → header interno
  (`crypto.c:290-330`), `ntime`/`nbits`/`nonce` little-endian, y
  `submitblock` con la serialización completa (header + varint + coinbase
  witness + txs) (`job.c:1177-1319`).

Además, `make diff` (500 casos, seed 7) contra el Go de referencia: 0 campos
discrepantes en `cb2`, ramas merkle, prevhash, versión final, nbits, ntime,
altura, coinbase (con la normalización de C-10), witness coinbase, merkle root,
header y bloque completo.

Detalles revisados que quedaron bien: el algoritmo de ramas merkle (par con par
desde el índice 1 y duplicado del último impar, `job.c:700-735`) es el
estándar y concatena siempre a la derecha (`crypto.c:223-244`); el conteo de
salidas de la coinbase incluye reward + obligatorias + witness + oracle
(`job.c:1038-1073`); las salidas obligatorias XEC (MinerFund, StakingRewards)
se descuentan del reward (`job.c:866-969`); el oracle DigiDollar se agrega
después del witness (`job.c:1061-1066`); `sp_coin_supports_segwit` excluye
BCH/XEC (`job.c:15-21`).

Reproducer AG-01 (propio, `/tmp/opencode/audit-ind-C-repro.c`, enlazado contra
los objetos release): job A validado con caché; job B con **nuevo id y seq**,
mismo merkle/versión, `prevhash` cambiado; la misma share:
`warm hash == cold-con-caché` pero `!= cold-sin-caché`. Es decir, la caché
devuelve un resultado que la validación fría del mismo job no reproduce.

### 4.4 Estadísticas (AG-03)

Hecho, reproducible: `sp_pool_note_share_sample` 20 000 veces y
`sp_pool_stats_get` → `n1 = n5 = n15 = 8192` (el anillo pisa las muestras
viejas). La fórmula `window_hashrate = diff_sum·2^32/ventana` (`api.c:217-224`)
es correcta; el problema es que `diff_sum` sólo contiene las últimas 8192
shares. A 3550/s: ventana real 2.31 s; factor de subestimación 60/2.31 ≈ 26
(1 min) y 900/2.31 ≈ 390 (15 min).

## 5. Gates

Ejecutados en `/tmp/opencode/audit-ind-C` sobre `f649fa2` (HEAD limpio):

| Gate | Resultado |
|---|---|
| `make` (`-Wall -Wextra -Werror`, release) | OK, sin warnings |
| `make test` | OK (`EXIT=0`) |
| `make test-asan` | OK (`EXIT=0`) |
| `make fuzz` (100 000, seed 1) | OK, `crashes=0` |
| `make tsan` (extra, no pedido) | OK, 0 reportes de ThreadSanitizer |
| `make diff DIFF_GO_REF=/tmp/opencode/go-ref DIFF_COUNT=500 DIFF_SEED=7` | OK, `cases=500 mismatching_fields=0` |
| Nodo real regtest (extra): bloques 1, 22 y 124 aceptados por Bitcoin Core 28.1.0 (el 124 con una tx real en el mempool) | OK |

Nota: `make fuzz` sólo ejercita el parser de sesión y los decoders SV2, no el
event loop ni el handshake Noise (`stratum.c:2626-2762`, `main.c:63-65`).

Con el patch aplicado (`patches/audit-independent-C.patch`): `make` OK, tests
unitarios OK y `make test` completo re-ejecutado (ver resultado abajo/§5.1).

### 5.1 Resultado con el patch

- `make`: OK sin warnings.
- `make test`: OK (`EXIT=0`) con el patch completo (config + job + stratum +
  unit), log `/tmp/opencode/audit-ind-C-test-final.log`.
- Probe en vivo: `mining.configure` responde las tres extensiones;
  `mining.ping` → `"pong"`; `min-bit-count = 16` (popcount de `0x1fffe000`).
- Segundo seed de fuzzing (extra, HEAD): `--fuzz 100000 --seed 42`, 0 crashes.

## 6. Límites de esta auditoría

- Sólo se probó un nodo real (Bitcoin Core regtest). BCH/XEC/DGB contra nodos
  reales no se repitieron acá (hay binarios en el host, pero el tiempo se
  concentró en el camino base + witness).
- El act3 opcional de Noise se validó contra el cliente de test del repo
  (autointerop); el Go de referencia no implementa act3, así que no hay
  contraste independiente con SRI/Braiins en esta pasada.
- Los hallazgos de concurrencia (AG-04/05/09) se basan en el modelo de memoria
  de C11 y en el código; el gate TSan no corre multi-loop ni fuerza esas
  carreras.
- Las cifras de throughput/latencia de `EHS-DESIGN.md` no se reprodujeron.
- No se tocó producción ni su base de datos; los procesos de producción
  (`/usr/local/bin/spiral-pool-c`) no se reiniciaron.
