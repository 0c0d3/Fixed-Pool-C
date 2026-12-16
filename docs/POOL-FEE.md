# Salida de comisión del pool (fee_address / fee_percent)

## Resumen

El pool C no implementaba la comisión del pool: `fee_address` y
`fee_percent` del YAML se ignoraban (SPC-27: las claves desconocidas se
descartan a propósito para aceptar el config completo de Spiral), y
`build_gbt_job` armaba un solo output de pago con todo el `coinbasevalue`
restante. El bloque DGB 24.744.061, encontrado por el C, tiene una única
salida de pago; el bloque 24.722.016, encontrado cuando servía el Go, tiene
pago al minero + 1% al `fee_address`.

El Go de referencia que incluye la comisión está en `/tmp/spiral-fee`
(`internal/jobs/manager.go`). El Go mainline de `/tmp/spiral/Spiral-Pool-main`
ya no tiene fee (modo SOLO sin comisión), por eso el harness diferencial
(`tests/diff_harness.c` + `/tmp/opencode/go-ref`) tampoco lo modela.

## Semántica del Go de referencia

Sobre `poolReward = coinbasevalue - MinerFund - StakingRewards` (clamp a 0):

1. `feeValue = int64(float64(poolReward) * feePercent / 100)` (truncamiento).
2. Si `feeValue <= 0` o `feeValue >= poolReward`, no se agrega fee.
3. Si no, `poolReward -= feeValue` y se emite un output separado con
   `feeValue` al script de `fee_address`.
4. El output del fee va inmediatamente después del output del minero, antes
   de MinerFund/StakingRewards, witness commitment y oracle.
5. `fee_address == address` **no** fusiona los outputs: siguen siendo dos.

Verificación con el bloque Go 24.722.016: total 245.17953428 DGB;
`trunc(24517953428 * 1%) = 245179534` sat = 2.45179534 DGB al fee y
242.72773894 DGB al minero. Coincide exacto con la evidencia.

## Causa raíz

- `struct sp_coin` no tenía `fee_address`/`fee_percent`: el parser YAML los
  descartaba como claves desconocidas.
- `build_gbt_job` escribía `out_count = 1 + witness + mandatory` y un solo
  output de recompensa.
- Ningún test cubría el armado del coinbase GBT (el harness diferencial no
  genera fee; `unit.c` solo prueba piezas de coinbase/merkle).
- El binario en producción (`/usr/local/bin/spiral-pool-c`) no contiene los
  strings `fee_address`/`fee_percent`: efectivamente no tenía el código.

## Fix

- `src/config.h`: campos `fee_address` y `fee_percent` en `struct sp_coin`.
- `src/config.c`: parseo de `fee_address`/`fee_percent` y validación
  (`0 <= fee_percent < 100`, `fee_address` obligatorio si `fee_percent > 0`).
- `src/job.c` (`build_gbt_job`): split idéntico al Go después de descontar los
  outputs obligatorios; output de fee separado, con el mismo redondeo y las
  mismas condiciones de descarte. Si `fee_percent > 0` y la config es inválida
  el job falla (fail closed) en vez de pagar todo al minero.
- `tests/fee_test.c`: regresión que falla antes del fix y pasa después:
  mismo address, address distinto, orden con witness+oracle, XEC con
  MinerFund/StakingRewards, valores límite, y config inválida.
- `tests/unit.c`: el YAML de prueba ahora incluye fee y se valida el parseo y
  los rechazos de `fee_percent >= 100` y fee sin address.

## Bloques de la DB (API local 8092)

`/api/blocks` devuelve 5 bloques (no más): el C sirvió desde el corte de
mediados de diciembre, así que los de diciembre 11-12 son del Go y los del
15-16 del C.

| Altura | Fecha UTC | Estado | Pool | Comisión |
|---|---|---|---|---|
| 24.719.580 | 2026-12-11 20:47 | paid | Go | no verificable sin RPC del nodo |
| 24.721.097 | 2026-12-12 03:05 | paid | Go | no verificable sin RPC del nodo |
| 24.722.016 | 2026-12-12 06:56 | paid | Go | **sí**: 2.45179534 DGB (evidencia) |
| 24.738.948 | 2026-12-15 02:22 | orphaned | C | **no**: binario sin fee; además huérfano |
| 24.744.061 | 2026-12-15 23:43 | confirmed | C | **no**: una sola salida (evidencia) |

No hay acceso RPC al nodo DGB (cookie/config en directorios sin permiso), así
que los coinbases de los bloques viejos no se pudieron leer desde acá; la
clasificación Go/C sale de las fechas, de `RESULT.md` (24.738.948 fue una
share aceptada por el C, submitblock `inconclusive`) y de la evidencia del
enunciado para 24.722.016 y 24.744.061.

## Pérdida económica

- Config actual: `fee_address == address` y el operador es el único minero.
  Las dos salidas irían a la misma wallet: la pérdida neta es **0**. En
  24.744.061 el fee que faltó es `trunc(242.48774656 * 1%) = 2.42487746 DGB`
  (quedó dentro del pago al minero, misma wallet).
- Si `fee_address` fuese otra wallet, cada bloque encontrado por el C habría
  perdido el 1% del reward (≈2.42 DGB en 24.744.061) a favor del minero.
- 24.738.948 no pagó nada por ser huérfano.
