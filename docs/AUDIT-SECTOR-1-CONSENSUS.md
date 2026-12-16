# Auditoría Sector 1/3 — Consenso: coinbase, merkle, header y submitblock

- **Proyecto**: `spiral-pool-c` (repo Fixed-Pool-C, C puro).
- **Base auditada**: `main` = `7bc211b` (contiene `adf83b7` y un commit de documentación).
- **Sector**: `src/job.c`, `src/share.c`, `src/crypto.c`, `src/crypto.h`, `src/job.h` y su
  camino (armado de coinbase legacy/witness, merkle root, BIP34, salidas
  obligatorias XEC, oráculo DigiDollar, version rolling BIP320, ntime, header de
  80 B, serialización del bloque, `submitblock`/BIP22).
- **Referencia**: Go `Spiral-Pool-main/src/stratum` (`internal/jobs/manager.go`,
  `internal/shares/validator.go`, `internal/daemon/client.go`,
  `internal/stratum/v1/handler.go`) y el harness diferencial del repo
  (`tests/diff_harness.c`, `tests/go_diff/`, `make diff`).
- **Método**: lectura completa del sector; comparación con el Go; harness
  diferencial; harness propio bajo ASan/UBSan que ejecuta el
  `sp_job_submit_block` real con RPC stubbeado (3.000 casos); validación
  end-to-end contra **Bitcoin Core v28.1 regtest** y **Bitcoin Cash Node v29.2
  regtest** reales.
- **Trabajo en**: worktree `/tmp/opencode/audit-sector1` (no se tocó el árbol
  compartido salvo la entrega de este documento y `patches/audit-sector-1.patch`).

No se afirma "libre de bugs": abajo se listan lo confirmado y corregido, las
divergencias con el Go, y los riesgos residuales.

## 1. Resumen

| ID | Hallazgo | Severidad | Evidencia | Fix | Test |
|----|----------|-----------|-----------|-----|------|
| S1-01 | `ntime` aceptado solo en `[job.ntime, job.ntime+7200]`; el Go acepta ±7200 s y corta en `0xF0000000`. Shares/bloques válidos rechazados si el ntime viene unos segundos atrás del template. | MEDIA | `src/share.c:97-98` (HEAD) vs Go `internal/shares/validator.go:853-888` | `src/share.c` (ventana ±7200 y tope `0xF0000000`) | `tests/unit.c` límites ±7200/±7201 y wrap; BTC Core regtest: antes rechazo `[20,"Invalid ntime"]`, después bloque 104 aceptado |
| S1-02 | `sp_job_manager_load_static` copia `test_template.merkle_count` al array de 32 sin verificar el tope. | BAJA (defensa en profundidad) | `src/job.c:617` (HEAD); `config.c:963-967,983` acota solo la ruta YAML | `src/job.c` (guarda `> SP_MAX_MERKLE`) | `tests/unit.c`: `merkle_count = SP_MAX_MERKLE+1` → `load_static` falla |
| S1-03 | `default_witness_commitment` se incluye aunque no sea un script OP_RETURN: se arma una coinbase witness con una salida "commitment" inválida. El Go lo descarta. | MEDIA | `src/job.c:1008` (HEAD) vs Go `internal/jobs/manager.go:1161-1176,1424-1468` | `src/job.c` (exige `wlen >= 2 && script[0] == 0x6a`) | `tests/diff_harness.c` corrompe 1 de cada 4 commitments segwit: con HEAD falla (caso 52 semilla 1), con el fix 0 diferencias |
| S1-04 | `version_bits` hex malformado (p.ej. `"00"`) lo rechaza el C; el Go lo ignora (lo trata como 0). | BAJA (divergencia, sin fix) | `src/share.c:111-129` (HEAD) vs `internal/stratum/v1/handler.go:428-437` | — (el C es más estricto; documentado) | Razonamiento contra el Go |
| S1-05 | `sp_dup_check_and_add_ex` no acota `r->en2_len` antes del `memcpy` a un área de 32 B de `buf`. | BAJA (no alcanzable hoy) | `src/share.c:209` | — (todos los llamadores pasan un `r` de `sp_share_validate`, que acota a 32) | Razonamiento; ver §5 |
| S1-06 | Si el job rota entre la validación de la share y `submitblock`, el bloque encontrado se descarta ("stale job"). | MEDIA (residual de diseño) | `src/job.c:1200-1204` | — (requiere historial de jobs/WAL como el Go) | Código; ver §5 |
| S1-07 | SV2 fija `en1=4`, `en2=8`; `job.c` arma el largo de scriptSig con `extranonce2_size` configurado. Con `extranonce2_size != 8` la coinbase SV2 es inválida. | BAJA (config no default) | `src/sv2_session.c:26-28,511-517,626-627` vs `src/job.c:988,1027` | — (fuera del sector; producción usa 8) | Lectura cruzada |
| S1-08 | SV2 pasa la máscara de versión sin descontar los bits fijados por el daemon; el chequeo de submit solo valida fuera de la máscara y `share.c` re-OR-ea los bits. Un minero SV2 con semántica BIP320 *replace* hashea un header distinto. | BAJA (SV2 + DGB DigiDollar) | `src/sv2_session.c:355-357,645` vs `src/share.c:139`; V1 sí descuenta (`src/stratum.c:1084-1086`) | — (fuera del sector) | Lectura cruzada |
| S1-09 | El commitment del oráculo DigiDollar se decodifica en `extra[].script[SP_MAX_ADDR=256]`; uno más largo se descarta con warning, el Go lo incluye. | BAJA (inferencia sobre el tamaño real) | `src/job.c:945-950` vs Go `internal/jobs/manager.go:1477-1481` | — | Lectura; tamaño real del bundle no verificado |
| S1-10 | Target de share por `long double` vs `big.Float` (53 bits) del Go: pueden diferir en los bits bajos y clasificar distinto una share exactamente en el borde. | BAJA (solo target de share) | `src/share.c:25-44` vs Go `validator.go:890-923` | — | Razonamiento; el target de red usa nBits exacto en ambos |

Severidad: **ALTA** = bloque inválido por consenso o corrupción de memoria;
**MEDIA** = share/bloque válido rechazado o bloque armado inválido en un caso
alcanzable; **BAJA** = borde, hardening o divergencia sin impacto práctico.

## 2. Hallazgos corregidos

### S1-01 `ntime`: ventana de un solo lado y sin tope de wrap

En HEAD (`src/share.c:97-98`):

```c
if (parse_hex_u32(ntime_hex, &ntime) != 0 || ntime < job->ntime ||
    (uint64_t)ntime > (uint64_t)job->ntime + 7200u) {
```

El Go (`internal/shares/validator.go:853-888`, `validateNTime`) hace:

- rechaza si `shareTime > 0xF0000000` o `jobTime > 0xF0000000`;
- acepta si `-7200 <= shareTime - jobTime <= 7200`.

Es decir, el C rechazaba toda share con `ntime` hasta 7200 s **anterior** al
`ntime` del job, que es un header perfectamente válido para el nodo (el
consenso solo exige `nTime > MTP` y `nTime <= now + 2 h`). Impacto real: un
minero con el reloj unos segundos atrás, o que baja el ntime, ve todas sus
shares rechazadas; si encontró un bloque, se pierde.

Reproducción end-to-end (Bitcoin Core v28.1 regtest, pool C en HEAD): share con
`ntime = job.ntime - 100` → `{'id': 4, 'result': None, 'error': [20, 'Invalid
ntime', None]}`, altura del nodo sin cambiar (103). Con el fix, la misma share
se acepta y el bloque 104 (`0a713621e72fff…`) es aceptado por el nodo.

Fix aplicado (`src/share.c`):

```c
if (parse_hex_u32(ntime_hex, &ntime) != 0 ||
    ntime > SP_MAX_REASONABLE_NTIME || job->ntime > SP_MAX_REASONABLE_NTIME ||
    (int64_t)ntime - (int64_t)job->ntime < -7200 ||
    (int64_t)ntime - (int64_t)job->ntime > 7200) {
```

La resta en `int64_t` evita el wrap cerca de `0xffffffff` (el defecto previo que
cubría el test SPC-I6); el tope `0xF0000000` lo cubre además al estilo Go.

### S1-02 Tope de merkle en la carga estática

`src/job.c:617` copiaba `t->merkle_count` y luego escribía
`j.merkle[i]`/`j.merkle_hex[i]` para `i < merkle_count`, con
`j` en el stack y arrays de `SP_MAX_MERKLE` (32). La ruta YAML valida el tope
(`config.c:963-967` y `983`), así que hoy no es alcanzable desde un archivo de
configuración, pero el job manager es una API que también usan tests/fuzz y un
llamador directo desbordaría el stack. Se agregó la guarda que devuelve `-1`.

### S1-03 Commitment witness que no es OP_RETURN

En HEAD (`src/job.c:1008`) se incluía cualquier hex decodificable de hasta 100
bytes como salida de witness commitment y se marcaba `has_witness`, por lo que:

- `coinb2` llevaba una salida "commitment" que no lo era, y
- `sp_job_submit_block` serializaba la coinbase en formato witness (valor
  reservado de 32 bytes).

El Go (`manager.go:1161-1176` y el fallback `1424-1468`) exige que el script
empiece con `0x6a` (OP_RETURN); si no, lo descarta y rearma `coinb2` sin
witness. El C ahora hace lo mismo (exige además `wlen >= 2`).

Reproducción diferencial: el generador de `tests/diff_harness.c` ahora
corrompe el primer byte del commitment en 1 de cada 4 casos SegWit. Con
`src/job.c` de HEAD y 400 casos (semilla 1), el caso 52 difiere: el C escribe
`cb2` con 5 salidas y coinbase witness; el Go, 4 salidas y coinbase legacy.
Con el fix: `cases=400 mismatching_fields=0` y `cases=1500
mismatching_fields=0` (semilla 7).

## 3. Divergencias con el Go sin fix

### S1-04 `version_bits` malformado

Un sexto parámetro `["...","...","aa"]` (no 8 hex) hace que
`sp_share_validate` responda 20 "Invalid version bits", mientras el handler Go
(`handler.go:428-437`) lo ignora y deja `VersionBits = 0`. Se deja el
comportamiento del C (más estricto) y se documenta: un `version_bits`
malformado es un bug del minero.

### S1-05 `r->en2_len` en el dedup

`sp_dup_check_and_add_ex` (`src/share.c:209`) copia `r->en2_len` bytes dentro
de `buf`, que reserva 32 para `en2`. Hoy todos los llamadores (V1 y SV2) pasan
un `struct sp_share_result` producido por `sp_share_validate`, que decodifica
con `out_cap = sizeof(out->en2) = 32`. No hay camino alcanzable con
`en2_len > 32`; queda como riesgo residual para futuros llamadores.

## 4. Propiedades verificadas como correctas (hecho, no inferencia)

| Propiedad | Evidencia |
|---|---|
| Header de 80 B: `version` LE, prevhash bswap32 por grupo, merkle directo, `ntime/nbits/nonce` LE | `tests/prop_test.c` (`test_header_layout`); diff harness compara `header` y `block` campo a campo contra el Go (`buildBlockHeader`): 2000 casos × semillas 7 y 99 antes de los fixes, 1500 casos semilla 7 después, 0 diferencias |
| prevhash: display → grupos invertidos (wire Stratum) → header = reversión total | Diff harness (`prevhash`); bloque real aceptado por Bitcoin Core regtest (el prevhash debe ser el padre exacto) |
| BIP34 minimal (OP_0/OP_N/ push con signo) | Diff harness con alturas 0,1,2,15,16,17,127,128,129,255,256,257,0x7fffff,0x800000,0x800001,0xffffff,1000000,3547000 y aleatorias contra `encodeHeight` del Go; coinbase real del bloque 103 empieza `0167` (altura 103) y Core lo aceptó |
| Merkle branches (duplicación impar incluida) | Diff harness (`branches`); `tests/rpc_mock_test.py` recalcula el árbol completo; bloque real con 2 transacciones aceptado |
| Coinbase legacy y witness (BIP141, valor reservado de 32 ceros, txid legacy para el merkle) | Diff harness (`coinbase`, `witness_coinbase`, `merkle`); Core regtest aceptó una coinbase witness con valor reservado y commitment sobre transacciones segwit reales |
| Version rolling BIP320 con semántica **OR** (como el Go, `buildBlockHeader:539-541`) | Diff harness (`base_version`, `final_version`); `tests/unit.c::test_version_rolling` (bit DigiDollar 0x00800000 dentro de la máscara); Core aceptó `versionHex=20002000` |
| `nBits` → target (SetCompact) | Vectores unitarios y comparación con `compactBitsToTarget`/`arith_uint256::SetCompact` (overflow, flag negativo, mantisa 0, exp <= 3) |
| Bloque enviado == share validada | `sp_job_submit_block` re-verifica `seq` e `id` bajo lock (`src/job.c:1200-1204`) y rearma desde el snapshot validado; harness propio ASan/UBSan con 3.000 plantillas aleatorias verifica header idéntico, merkle recomputado, coinbase y transacciones byte a byte en el `submitblock` real; `tests/unit.c` cubre el rechazo por job rotado |
| Resultado BIP22 | `tests/unit.c::test_submitblock_result`; nodo real devuelve `null` → `SP_SUBMIT_OK`; `rpc_mock_test.py` cubre `"inconclusive"` (estado `orphaned`) y `null` |

## 5. Riesgos residuales

1. **Bloque encontrado en una carrera de template (S1-06)**: si el job rota
   entre validar y enviar, `sp_job_submit_block` rechaza por stale y el bloque
   se pierde (se registra `status=pending`). Es el precio de garantizar que se
   envía exactamente el job validado. Arreglarlo requiere historial de jobs con
   sus transacciones (el Go lo tiene) o un WAL de bloques.
2. **Sin verificación ni reintento a nivel de bloque**: solo existen los
   reintentos de transporte de `sp_rpc_call`; un error del nodo descarta el
   bloque (el Go verifica con `getblockhash`/`preciousblock` y reintenta).
3. **`duplicate-inconclusive` se clasifica como duplicado** y se registra como
   `submitted`; es un bloque conocido pero no necesariamente en la mejor
   cadena (afecta contabilidad, no consenso).
4. **Template "sin cambios"**: `sp_job_manager_refresh` conserva el job (y su
   `gbt`) si no cambian altura/prevhash/version/nbits, aunque cambien
   transacciones, `coinbasevalue` o `curtime`. `jm.current` y `jm.gbt` quedan
   siempre consistentes entre sí (el par se reemplaza junto), pero el pool
   puede minar un set de transacciones/valor de fees viejo dentro del mismo
   tip. El bloque sigue siendo válido mientras esas transacciones sigan siendo
   válidas.
5. **SV2 (S1-07/S1-08)**: acoplamiento a `extranonce2_size == 8` y máscara de
   versión sin descontar bits del daemon. Producción usa 8 y DGB/DigiDollar por
   V1 está cubierto; SV2 merece su propio fix en su sector.
6. **Oráculo DigiDollar (S1-09)**: tope de 256 B para el script del commitment.
   Si el bundle real fuera mayor, la salida se omite y los mint/redeem de
   DigiDollar podrían no confirmar (el bloque sigue válido). No se verificó el
   tamaño real del bundle.
7. **Precisión de dificultad (S1-10)**: `sp_difficulty_to_target` en `long
   double` vs `big.Float` del Go. Solo afecta shares en el borde exacto del
   target de sesión; el target de red usa `nBits` exacto.
8. **`sp_coin_supports_segwit` por prefijo de símbolo**: devuelve true para
   DOGE/PEP (el Go devuelve false) y `sp_gbt_params_for_symbol` pide segwit para
   ellas. El C declara soporte solo DGB/BTC/BCH/XEC (README), así que no afecta
   a las monedas soportadas.
9. **Salidas obligatorias mayores que `coinbasevalue`**: se clampea el reward
   del pool a 0 pero se pagan las salidas completas, igual que el Go → el nodo
   rechazaría por `bad-cb-amount`. Depende de un template roto del nodo.
10. **Dedup**: ring de 4096 claves SHA256d (pool-wide); job_id se trunca a
    `SP_MAX_ID` si fuera más largo (hoy los ids son de 16 hex).

## 6. Validación con nodos reales (regtest, sin sudo, datadirs en /tmp)

- **Bitcoin Core v28.1** (`/opt/bitcoin-core/bin/bitcoind -regtest`):
  - Bloque 103 aceptado con 2 transacciones de mempool (una con witness) y
    versión rolled `0x20002000`: `6420ae5d…`, coinbase `0167 05 6175646974 0c …`
    (BIP34 altura 103), `txinwitness` = 32 ceros.
  - Con el fix S1-01, bloque 104 con `ntime = template - 100`: `0a713621…`
    aceptado. Antes del fix, la misma share era rechazada por el pool.
- **Bitcoin Cash Node v29.2** (`bitcoind -regtest`): bloque a altura 2
  `0b739582…` aceptado, coinbase legacy, salida P2PKH desde cashaddr
  `bchreg:` (valida el camino sin SegWit).
- **DigiByte v9.26.7 regtest**: no utilizable para el pool C porque regtest solo
  expone `pow_algo: scrypt` y el C mina SHA256d (se verificó con
  `getblocktemplate`); la ruta DGB queda cubierta por el diff harness y los
  vectores unitarios.
- **eCash**: no hay daemon disponible en este entorno (solo `ecash-cli`). Las
  salidas obligatorias MinerFund/StakingRewards se validaron contra el Go y
  `rpc_mock_test.py`, no contra un nodo eCash real.

## 7. Gates ejecutados en el worktree

| Gate | Resultado |
|---|---|
| `make` | OK, sin warnings (`-Werror`) |
| `make test` | OK, exit 0 (corrida final en `tests/unit.c`+`src/*.c` definitivos) |
| `make test-asan` | OK, sin reportes ASan/UBSan/LSan |
| `make diff DIFF_COUNT=400` | `cases=400 mismatching_fields=0` (semilla 1) |
| `make diff DIFF_COUNT=1500 DIFF_SEED=7` | `cases=1500 mismatching_fields=0` |
| `make diff-asan DIFF_COUNT=300 DIFF_SEED=11` | `cases=300 mismatching_fields=0` |
| `unit_tests` compilado con objetos ASan/UBSan | OK |
| Harness propio de submit (ASan/UBSan, 3.000 casos) | OK, sin errores de memoria |

## 8. Reproducción

```sh
git -C <proyecto> worktree add /tmp/opencode/audit-sector1 HEAD
cd /tmp/opencode/audit-sector1
git apply <proyecto>/patches/audit-sector-1.patch
make && make test && make test-asan
make diff DIFF_COUNT=1500 DIFF_SEED=7
```

Para la prueba con nodo real: `bitcoind -regtest` (Core), pool con
`symbol: BTC`, dirección bech32 `bcrt1…`, dificultad inicial mínima, y un
cliente Stratum que minee un nonce con `sha256d(header) <= target(nBits)`.
