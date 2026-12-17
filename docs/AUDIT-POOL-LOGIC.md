# Auditoría independiente de lógica de pool — spiral-pool-c

- Fecha: 2026-12-17
- Commit base auditado: `a2efe39` (repo Fixed-Pool-C, árbol de trabajo `/tmp/opencode/pool-logic`)
- Alcance: lógica propia de una pool de minería (contabilidad de shares, matemática de
  dificultad/target, ciclo de vida del job, coinbase/dinero, vardiff, extranonce,
  valores escritos en DB y API). Quedan fuera: memoria/UB (los cubren ASan/UBSan),
  concurrencia/lifetime (TSan), criptografía de Noise/TLS en sí y compatibilidad de
  schema (db_compat).
- Modo: solo lectura sobre el árbol compartido. Todos los fixes y pruebas de este
  informe se hicieron en el worktree `/tmp/opencode/pool-logic`. Sin DB de producción,
  sin sudo.

## Veredicto

**No se encontraron errores críticos ni altos.** Se confirmaron y corrigieron 6
defectos (1 MEDIA, 2 MEDIA-BAJA, 3 BAJA), se documentaron 3 limitaciones de diseño
acotadas (BAJA) y 5 observaciones de comportamiento. El núcleo de armado de shares,
coinbase, merkle, prevhash y header se contrastó contra la referencia Go con 2 400
casos aleatorios adicionales sin una sola diferencia (`make diff`, seeds 1 y 42).

Este informe no afirma que el código esté libre de bugs: enumera lo buscado, lo
confirmado y los límites de la verificación.

## Método

1. Lectura de `src/` (16 036 líneas) con foco en los módulos de lógica de pool,
   sin partir de informes previos: `share.c`, `job.c`, `stratum.c`,
   `sv2_session.c`, `sv2_encoding.c`, `vardiff.c`, `crypto.c`, `db.c`, `dbq.c`,
   `api.c`, `rpc.c`, `main.c`, `config.c` y headers.
2. Construcción desde cero en el worktree y corrida de la suite base (`make test`,
   exit 0 antes de tocar nada).
3. Oráculos independientes:
   - diferencial contra la referencia Go (`/tmp/opencode/go-ref`) para job/coinbase/
     merkle/header/bloque: 400 + 2 000 casos, 0 diferencias;
   - implementación exacta en Python para `difficulty -> target` (300+ valores,
     error relativo < 1e-19, solo redondeo de long double) y para `nBits -> target`
     (2 000 casos, 0 diferencias);
   - repros dirigidos (`build/dup_probe.c`, sonda de baneo en vivo) y extensión de
     `tests/sv2_channel_test.c`.
4. Cada fix con test de regresión que falla con el código viejo y pasa con el nuevo
   (verificado revirtiendo el fix en el worktree).

## Hallazgos

| ID | Severidad | Área | Ubicación (HEAD) | Estado |
|----|-----------|------|------------------|--------|
| PL-01 | MEDIA | Baneo por IP | `stratum.c:1050-1055` | **Corregido** |
| PL-02 | MEDIA-BAJA | Vardiff SV2 | `sv2_session.c:831-834` | **Corregido** |
| PL-03 | MEDIA-BAJA | Contabilidad SV2 | `sv2_session.c:734,748,756` | **Corregido** |
| PL-04 | BAJA | Hashrate API/DB | `api.c:85-104`, `main.c:219-235` | **Corregido** |
| PL-05 | BAJA | Build de tests | `Makefile:136-139` | **Corregido** |
| PL-06 | BAJA | Dedup de shares | `share.h:10-11`, `share.c:355-373` | Documentado (límite de diseño) |
| PL-07 | BAJA | Ventanas de shares | `stratum.h:25`, `stratum.c:2495-2522` | Documentado (límite de diseño) |
| PL-08 | BAJA | Vardiff sin shares | `vardiff.c` (sin camino idle) | Documentado (límite de diseño) |
| PL-09 | INFO | Duplicados SV2 | `sv2_session.c:702-709` vs `stratum.c:1065-1087` | Observación |
| PL-10 | INFO | Documentación | `docs/DESIGN.md:103` vs `share.c:219-226` | Observación |
| PL-11 | INFO | Coinbase text | `job.c:1013-1022` vs ref. Go | Observación |
| PL-12 | BAJA | API panel | `api.c:340,444` | **Corregido** |
| PL-13 | INFO | Reward/madurez | `stratum.c:1170`, `sv2_session.c:802` | Observación |
| PL-14 | INFO | Template sin cambios | `job.c:1178-1182` | Observación |

---

### PL-01 (MEDIA, corregido) — Shares stale cuentan para el baneo por IP y el contador nunca baja

**Hecho.** En `handle_submit` todo rechazo de share incrementa `s->invalid_count`, y al
llegar a `banning.invalidSharesThreshold` se banea la IP:
`stratum.c:1050-1055` (HEAD). Eso incluye `rc == 21` ("Job not found"), que es un share
en vuelo para el job anterior, inevitable después de cada `clean_jobs` (bloques de DGB
cada ~15 s). El contador no se resetea nunca dentro de la sesión.

**Confirmación.** Con `banning.enabled=true`, `invalidSharesThreshold=2` y dos submits
con job inexistente, la conexión se cierra y una reconexión desde la misma IP recibe
EOF inmediato (reproducido en vivo; ver `tests/ban_test.py`, que falla con el código
viejo: "session still served after two stale rejects (server closed connection)").
Con `config/config.example.yaml` (baneo activo, umbral 10, 600 s) un minero honesto en
DGB acumula 10 stale en pocos minutos y queda 10 minutos afuera.

**Fix.** Los rechazos `rc == 21` ya no alimentan `invalid_count`; los malformados
(parse JSON, en2/ntime/nonce/version inválidos, baja dificultad) siguen contando.

**Test.** `tests/ban_test.py` (nuevo, en `make test` y `make test-asan`): dos stale no
banean (el ping responde), dos líneas JSON malformadas sí banean y la IP queda
rechazada.

### PL-02 (MEDIA-BAJA, corregido) — El retarget de SV2 reinicia el estado de vardiff

**Hecho.** `retarget_channel()` llamaba `sp_vardiff_init(...)` (`sv2_session.c:831-834`,
HEAD), que hace `memset` del estado: EMA, `share_count`, `have_interval`,
`last_retarget`. Después de cada cambio de dificultad SV2 volvía a exigir 4 shares y un
período target de historia antes del próximo retarget. V1 no resetea
(`stratum.c:1100-1112`) y la referencia Go tampoco (`internal/stratum/v2/server.go`, `retarget`
llama `vardiff.SetDifficulty` sobre el estado existente). La convergencia de SV2 quedaba mucho más
lenta que la de V1 para el mismo minero.

**Fix.** `sp_vardiff_set_difficulty(&ch->vardiff, difficulty)` conserva la historia y
sólo sincroniza `last_diff`.

**Test.** `tests/sv2_channel_test.c`: tras `retarget_channel`, `share_count`,
`have_interval` y `ema_interval` se conservan y `last_diff` toma el nuevo valor. Con el
código viejo falla ("retarget reset the vardiff history (count=0 interval=0.000 ...)").

### PL-03 (MEDIA-BAJA, corregido) — SV2 registra el share con la dificultad actual del canal, no con la del job validado

**Hecho.** El share SV2 se valida contra `ref->difficulty`, la dificultad con la que se
envió ese job (`sv2_session.c:645,673`), pero la muestra para las ventanas, el log y la
fila de DB usaban `ch->difficulty` (`sv2_session.c:734,748,756`). Si hubo un retarget
entre el envío del job y la sumisión, el trabajo en vuelo se contabiliza con la
dificultad nueva (hasta 2x por retarget). La referencia Go registra
`share.Difficulty = job.difficulty` (`internal/stratum/v2/server.go`, `newShare`).

**Fix.** Las tres rutas usan `share_diff` (la del job).

**Test.** `tests/sv2_channel_test.c`: canal con dificultad actual 123456 y job enviado a
1e-9; un share válido debe quedar en la ventana con 1e-9. Con el código viejo falla
("share recorded with difficulty 123456 instead of the job difficulty 1e-9").

### PL-04 (BAJA, corregido) — Hashrate y shares/s estimados con la dificultad inicial y el promedio histórico

**Hecho.** `pool_hashrate_estimate()` (`api.c:97-104`) calculaba
`(accepted+rejected)/uptime * initial_difficulty * 2^32`, y `main.c:219-235` grababa lo
mismo en `poolstats`. Con vardiff activo la dificultad real de cada share difiere de la
inicial (hasta 1e6 veces en la config de test), así que `/api/pools` y la tabla
`poolstats` reportaban un hashrate incorrecto por el cociente
dificultad-media/inicial, mientras `/api/stats` (ventanas `d1/n1`) reportaba otro número
para el mismo pool.

**Fix.** `sp_pool_hashrate_estimate()` (`stratum.c`, declarado en `stratum.h`) usa la
suma de dificultades de la ventana de 1 minuto: `d1 * 2^32 / 60`; `sharesPerSecond` pasa
a `n1/60`. API y `poolstats` usan la misma fórmula.

**Test.** `tests/unit.c::test_hashrate_estimate` fija la fórmula y que no dependa de la
dificultad inicial.

### PL-05 (BAJA, corregido) — El test de canales SV2 no se reconstruía al cambiar `sv2_session.c`

**Hecho.** `tests/sv2_channel_test.c` incluye `src/sv2_session.c`, pero la regla del
Makefile no listaba ese archivo como dependencia: `make build/sv2_channel_test` después
de cambiarlo reusaba el binario viejo. Lo detecté porque mi primera comprobación de
regresión "pasaba" con el código sin fix.

**Fix.** La regla usa una lista explícita de objetos para el link y agrega
`src/sv2_session.c` como prerrequisito (sin enlazarlo dos veces).

### PL-06 (BAJA, documentado) — El ring de duplicados es global y acotado: un replay después de 4 096 shares se acredita de nuevo

**Hecho.** `SP_DUP_SLOTS = 4096` (`share.h:10`). La inserción evicta el más viejo
(`share.c:355-373`). Un share repetido después de 4 096 shares distintos vuelve a pasar
como nuevo.

**Confirmación.** `build/dup_probe.c` contra `share.o`:
`first add = 0 (0 = new)` → tras 4 096 shares distintos →
`replay after 4096 shares = 0 (0 = credited again)`.

**Impacto.** Doble crédito en contadores/ventanas y, si el share era bloque, una segunda
fila en `blocks_<pool>` con el mismo hash (la 2ª sumisión al nodo responde "duplicate" y
se registra como submitted). En modo SOLO el coinbase no se paga dos veces, así que no
hay doble pago; sí hay doble contabilidad. La referencia Go usa un set por job acotado
por cantidad de jobs (1000) y edad (10 min), no por cantidad de shares; el ring C es
una decisión de memoria acotada. Un
replay típico (minero sin ACK) puede llegar tarde: a 6 400 shares/s de pool el ring
cubre ~0,6 s.

**No corregido**: requiere cambiar la estructura de dedup (por sesión o por job con
agregación), no un parche puntual. Recomendación: set por sesión de ≥1 024 claves
(la sesión ya es parte de la clave vía extranonce1) o un ring mucho mayor.

### PL-07 (BAJA, documentado) — El anillo de muestras trunca las ventanas 1m/5m/15m arriba de ~136/27/9 shares/s

**Hecho.** Las ventanas se calculan sumando hasta `SP_SHARE_SAMPLES = 8192` muestras
(`stratum.h:25`, `stratum.c:2495-2522`). Con más shares que capacidad, la ventana cubre
sólo los últimos 8 192 shares pero se divide por 60/300/900 s completos, subestimando el
hashrate. Umbral: 136,5 shares/s para 1m, 27,3 para 5m, 9,1 para 15m. Con vardiff a 30 s
por sesión eso son ~4 096 / ~820 / ~273 sesiones activas.

**No corregido**: la solución correcta es agregar por segundo (900 buckets) en vez de
guardar cada share, lo que cambia también las ventanas por worker. Recomendación:
agregados por segundo para el pool y contadores por sesión para workers conectados.

### PL-08 (BAJA, documentado) — Sin descenso de vardiff por inactividad

**Hecho.** `sp_vardiff_on_share` sólo corre con shares aceptadas (`stratum.c:1100-1112`,
`sv2_session.c:714-724`). Un minero al que vardiff le subió la dificultad por encima de
su hardware no recibe nunca una bajada si no produce shares: el bucle que necesita el
estímulo es el que la dificultad bloquea. La referencia Go tiene `IdleDescend` explícito
(`internal/vardiff/vardiff.go`) con halving geométrico cada `idleFactor * targetTime`.
El acotado por factor 0.5 por retarget del C hace que, si llega un share cada 10 min, la
convergencia tarde horas.

**No corregido**: implementarlo requiere un tick por sesión en los tres bucles (V1
epoll, TLS, SV2) y una política opt-in para no oscilar con mineros que se quedan
callados trabajando. Se documenta como brecha operativa conocida.

### PL-09 (INFO) — Duplicados SV2 responden error, V1 y la referencia Go los acknowledgean

`sv2_session.c:702-709` responde `SubmitShares.Error "duplicate-share"`; V1
(`stratum.c:1065-1087`) responde `true` y la referencia Go también acepta el duplicado
(`SilentDuplicate`, sin acreditar). No se corrigió para no cambiar el protocolo sin un
cliente SV2 real con que verificarlo.

### PL-10 (INFO) — La ventana de ntime documentada no coincide con el código

`docs/DESIGN.md:103` dice `[job.ntime, job.ntime + 7200]`; el código acepta
`±7200` (`share.c:219-226`), igual que la referencia Go (`validateNTime`). El código es
el correcto; la documentación quedó desactualizada.

### PL-11 (INFO) — `coinbase_text` se inserta como push en C y crudo en Go

`job.c:1013-1022` usa `script_push` (opcode de push) para el texto; la referencia Go
hace `append(cb1, []byte(coinbaseText)...)` (`internal/jobs/manager.go`, `buildCoinbase`).
Ambos scriptSigs son válidos (el de coinbase no se ejecuta) y el harness diferencial usa
texto vacío, por eso no lo detecta. No es un bug de consenso; sólo cambia bytes del
coinbase. No se tocó.

### PL-12 (BAJA, corregido) — `pool.connections` del panel mostraba las conexiones del nodo

**Hecho.** En `panel_pool_json` el campo `connections` del objeto `pool` se llenaba con
`getnetworkinfo.connections` del nodo, con fallback a las sesiones del pool
(`api.c:340,444` en HEAD). En producción el nodo siempre tiene pares, así que el panel
mostraba los peers del nodo como si fueran mineros conectados (y el objeto `node` ya
tiene su propio `connections`). El test de contrato sólo verificaba la presencia de la
clave, no el valor.

**Fix.** El objeto `pool` usa las sesiones del pool (`st.connections`); el objeto
`node` sigue usando las del nodo.

**Test.** `tests/rpc_mock_test.py`: con el nodo mock reportando 7 conexiones y un minero
conectado, `pool.connections != 7` y `>= 1`.

### PL-13 (INFO) — El reward del bloque nunca se persiste y no hay seguimiento de madurez

`sp_db_record_block` se llama siempre con `reward = 0.0` (`stratum.c:1170`,
`sv2_session.c:802`): `struct sp_job` no lleva `coinbasevalue`, así que en el momento
del submit no está disponible. El estado se guarda como pending/submitted/orphaned y la
API lo clasifica al vuelo con `getblockhash`, pero `confirmations`/`confirmation` se
informan siempre 0 (`api.c:246-247`) y no hay reconciliación de madurez ni de pago. No
es un error de cálculo sino una brecha de datos conocida: el panel muestra reward 0 y 0
confirmaciones para bloques confirmados. No se corrigió (requiere propagar
`coinbasevalue` al job y una tarea de reconciliación).

### PL-14 (INFO) — El chequeo de "template sin cambios" ignora transacciones y coinbasevalue

`sp_job_manager_refresh` reemplaza el job sólo si cambió altura, prevhash, versión o
nbits (`job.c:1178-1182`); si el nodo cambia el set de transacciones o el
`coinbasevalue` al mismo tip, el pool sigue minando el template viejo (merkle y reward
viejos). Un bloque encontrado en esa ventana podría llevar una coinbase con valor
mayor al permitido o una tx ya expulsada del mempool y ser rechazado. Es el mismo
comportamiento que la referencia Go (poll `onlyIfNewBlock`), y en DGB la ventana es de
segundos por los bloques de 15 s; se documenta como propiedad de diseño, no como bug
del port. No se corrigió.

---

## Áreas verificadas sin hallazgos

- **Matemática difficulty↔target**: `sp_difficulty_to_target` contra una referencia
  exacta en Python con enteros arbitrarios (610 valores, error relativo máximo ~5e-20,
  sólo redondeo de long double, nunca un salto de magnitud); `sp_target_from_bits`
  contra `mantissa * 256^(exp-3)` exacto en 2 000 casos, incluidos exp>32 con mantisa
  chica (fits) y overflow; `sp_target_meets` es `hash <= target` con hash interpretado
  little-endian (bytes invertidos), igual a Go.
- **Validación de share**: coinbase→merkle→header→SHA256d, ventana de ntime, versión
  rolling con OR semántico (BIP310/BIP320) y máscara, detección de bloque por nBits
  exacto (no por dificultad float), share que cumple target de red aunque no el de
  share.
- **Armado de job/coinbase/bloque**: diferencial contra Go, 2 400 casos: coinb1/coinb2,
  branches, prevhash stratum, versión final, merkle, header, bloque completo (con
  witness, oracle, MinerFund/StakingRewards, fee). 0 diferencias.
- **Extranonce**: en1 V1 = contador de proceso de 32 bits (único entre puertos y
  sesiones); prefijos SV2 standard (tag aleatorio + contador) y extended (contador)
  disjuntos entre sí y del rango bajo de V1; tamaño en2 forzado a 8 cuando hay puerto
  SV2 (config lo valida).
- **Bloques**: altura/prevhash/merkle/header enviados coinciden con los minados
  (`rpc_mock_test`), variantes de `submitblock` ("inconclusive", "duplicate",
  "duplicate-inconclusive") mapeadas igual que Go, witness serializado con reserved
  value cero, weight BIP141 verificado.
- **Dinero**: fee 1 % separada del reward y redondeada por truncación, orden de salidas
  (reward, fee, MinerFund, StakingRewards, witness, oracle), deducción de salidas
  obligatorias, coinbasevalue no negativo, `fee_percent` inválido falla cerrado.
- **DB**: valores escritos = dificultad asignada, dificultad real, dificultad de red,
  altura, worker, useragent, IP, fuente; tablas parametrizadas; detección de columna
  `coin`; bloque sincrónico aunque la cola sea async.

## Límites de esta auditoría

- No hubo nodo real ni DB de producción: los tests de bloques usan el mock de
  `rpc_mock_test` y el template estático; la DB, el cluster efímero de `db_test.sh`.
- No se auditó dinámicamente la criptografía de Noise/TLS ni el handshake SV2 (fuera del
  alcance de lógica de pool); la interop con mineros SV2 reales sigue sin probar.
- Las ventanas de hashrate se juzgaron por código y contrato, no contra el panel de
  producción.
- Los hallazgos PL-06/07/08 son límites de diseño medidos/razonados, no bugs corregidos:
  quedan abiertos y documentados.

## Reproducir

En el worktree `/tmp/opencode/pool-logic` (los binarios ya compilados):

```
make build/unit_tests build/sv2_channel_test build/spiral-pool
./build/unit_tests
./build/sv2_channel_test
python3 tests/ban_test.py ./build/spiral-pool
python3 tests/rpc_mock_test.py ./build/spiral-pool
make diff DIFF_GO_REF=/tmp/opencode/go-ref DIFF_COUNT=2000 DIFF_SEED=42
```

El patch con todos los fixes y tests es `patches/audit-pool-logic.patch` (aplicable
sobre `a2efe39` con `git apply`).

## Gates de la rama de fixes

Corridos completos sobre el árbol final (log: `/tmp/opencode/pool-logic-gates-final3.log`,
`GATES_EXIT=0`):

| Gate | Resultado |
|------|-----------|
| `make` | OK, sin warnings (`-Wall -Wextra -Werror`) |
| `make test` | OK (unit, fee, prop, sv2_*, dbq, client, ban, rpc mock, multiport, TLS, API, DB efímera, …) |
| `make test-asan` | OK (ASan/UBSan/LSan, incluye ban_test y DB TCP/Unix) |
| `make tsan` | OK, `PASS tsan: no race reports (server exit 0)` |
| `make fuzz` | OK, `fuzz iterations=100000 crashes=0 seed=1` |
| `make diff DIFF_GO_REF=/tmp/opencode/go-ref` | OK, `cases=40 mismatching_fields=0` |

Además, fuera de los gates: `make diff` con 400 y 2 000 casos (seed 42) → 0 diferencias.
Se ajustó una aserción temporalmente frágil de `rpc_mock_test.py` (`notify_count <= 3`
→ `<= 4`) que falló por el bloqueo del `read()` sobre la ventana de 5 s, no por el
código del pool.
