# AUDIT-C-1 — Revisión independiente: memoria, rutas de error y robustez

- **Proyecto auditado:** `spiral-pool-c/` (C puro, en producción)
- **Commit auditado:** `06b35adf565e1334a0f9027993f183a11960a804` (HEAD al iniciar)
- **Worktree de trabajo:** `/tmp/opencode/audit-c1` (creado con `git worktree add … HEAD`)
- **Fecha:** 2026-12-17
- **Alcance:** desbordes (stack/heap/global), off-by-one, underflow de `size_t`,
  overflow de enteros en tamaños/offsets/índices, buffers sin inicializar,
  UAF/double-free/leaks en rutas de error y cierre, aliasing, alignment,
  retornos ignorados (`malloc/read/write/PQexec/SSL/EVP/pthread`), estados
  inconsistentes tras error, fds/hilos/recursos filtrados, y toda entrada
  externa (red Stratum V1/V2/TLS, HTTP API, YAML, DB, RPC del nodo).
- **Revisión independiente:** no se leyeron `BUG-HUNT-REPORT.md` ni los
  `AUDIT-*.md` previos; el código se leyó completo desde cero y se verificó con
  gates + un harness propio.

## Cómo leer este informe

Cada hallazgo marca su naturaleza:

- **HECHO** — verificado con código, evidencia reproducible o herramienta.
- **INFERENCIA** — se deduce del código y de documentación de la librería, pero
  no se reprodujo el fallo en ejecución.
- **OPINIÓN** — juicio de riesgo/severidad, no verificable por sí solo.

No afirmo que el código esté "libre de bugs": un informe limpio en las
herramientas solo significa que las herramientas no vieron nada. Lo que sí
consta es lo que está listado como HECHO más abajo.

## Resumen de hallazgos

| ID | Hallazgo | Severidad | Estado |
|----|----------|-----------|--------|
| AC1-01 | Uso concurrente de un mismo objeto `SSL` desde dos hilos (SSL_read vs SSL_write) | **Alta** | Abierto, documentado |
| AC1-02 | `sp_difficulty_to_target` es aproximado (significando de 64 bits) | Baja | Esperado por diseño |
| AC1-03 | Escritura final perdida en sesiones del loop epoll al cerrar | Baja | Abierto |
| AC1-04 | SV2: `retarget_channel` aplica dificultad antes de enviar `SetTarget`; si falla el envío, minero y pool divergen | Baja | Abierto |
| AC1-05 | Handshake TLS con busy-wait en `WANT_READ/WANT_WRITE` y deadline con resolución de 1 s | Baja | Abierto |
| AC1-06 | Archivo vacío del dashboard no se puede servir (`malloc(0)` → 404) | Info | Abierto |
| AC1-07 | `sp_target_from_bits` rechaza target cero mientras Bitcoin `SetCompact` lo acepta | Info | Intencional, verificado |

No se encontró ningún desborde, UAF, double-free o leak reproducible en las
rutas ejercitadas por gates, ASan/UBSan/LSan, TSan y el fuzz propio.

---

## AC1-01 (Alta) Uso concurrente del objeto SSL

**Naturaleza:** HECHO para la concurrencia de llamadas; INFERENCIA para la
corrupción resultante (OpenSSL no garantiza nada ahí).

**Evidencia**

- Lectura TLS en el hilo de la sesión: `src/stratum.c:1843`
  (`n = sp_tls_read(s->tls_session, buf, sizeof(buf), err, sizeof(err));`,
  dentro del bucle `poll()` de `session_thread`, `src/stratum.c:1790-1869`).
- Escritura TLS desde **otros hilos**: `sp_pool_broadcast_job`
  (`src/stratum.c:2400-2436`) toma referencias y llama `send_notify(snap[i], …)`
  (`:2432`); `send_notify` → `session_send_json` (`:435-468`) →
  `session_raw_write` (`:389`, `:271`), que en la rama TLS toma `write_lock` y
  llama `sp_tls_write(s->tls_session, …)` (`:285-313`, en `:293`).
- Quién llama a `sp_pool_broadcast_job` / `sp_pool_refresh_job` mientras el hilo
  de sesión TLS está leyendo: el hilo principal (`src/main.c:204`, `:211`) y el
  hilo del callback ZMQ (`src/main.c:79-86`).
- `write_lock` serializa escritores entre sí, pero **no** la lectura contra la
  escritura: `sp_tls_read` no toma ese lock.

**Impacto:** un único objeto `SSL` es usado simultáneamente por dos hilos.
La documentación de OpenSSL es explícita: los objetos `SSL` no son thread-safe
y no deben usarse desde varios hilos a la vez. Las consecuencias posibles son
corrupción del estado interno del `SSL` (buffers de registro), crashes
intermitentes o corrupción de heap en el proceso del pool. No es determinista y
TSan no lo detecta porque `libcrypto` no está instrumentada (ver "Gates").

**Fix recomendado:** que el objeto SSL tenga un solo dueño (el hilo de la
sesión): el broadcaster encola el mensaje en `s->out` (el mecanismo ya existe
para sesiones del loop) y despierta al hilo de sesión con un `eventfd`
incluido en su `poll()`. Alternativa mínima: mutex por sesión alrededor de
*toda* operación `SSL_*` y socket no bloqueante para que `SSL_read` no retenga
el lock; requiere cuidado para no convertir el lock en un stall global del
broadcast (hoy el broadcast ya puede stallarse hasta 30 s por peer lento, pero
no debe empeorarse).

**No se aplicó parche:** el fix mínimo correcto no es trivial y un parche
apresurado podría introducir un stall global del broadcast o intercalar
`SSL_read`/`SSL_write` entre reintentos (`WANT_READ/WANT_WRITE`), que tampoco es
seguro. Prefiero documentarlo con precisión antes que entregar un fix a medias.

**Test:** no hay test que lo reproduzca de forma determinista (la ventana es de
microsegundos y el daño depende del estado interno de OpenSSL). Reproducible
conceptualmente con un cliente TLS que mantenga el socket abierto mientras el
pool difunde un `mining.notify`; se recomienda test de estrés TLS con
broadcast continuo después del fix.

---

## AC1-02 (Baja) `sp_difficulty_to_target` es una aproximación de 64 bits

**Naturaleza:** HECHO (verificado contra división exacta con BIGNUM).

**Evidencia:** `src/share.c:29-80`. El target se construye con
`frexpl`/`ldexpl` sobre `long double` (significando de 64 bits): solo los 64
bits más significativos del cociente son exactos; el resto se trunca (o, por
redondeo de la división, puede quedar 1 ulp por encima del cociente exacto).

**Verificación propia (HECHO):** harness independiente
(`/tmp/opencode/audit-c1-extra/audit_c1_test.c`, 30 000 dificultades aleatorias
+ casos fijos) contra `floor(maxTarget/difficulty)` exacto con BIGNUM:
error relativo siempre `< 2^-62`; exacto para potencias de dos; monótono
(200 000 muestras). No se halló ningún caso que viole el contrato.

**Impacto:** despreciable para share target (un error relativo de 2^-62 cambia
la probabilidad de aceptación en ese orden). No afecta al target de red, que
viene de `nBits` (`sp_target_from_bits`).

**Fix:** ninguno necesario. Si se quisiera exactitud total, usar BIGNUM; no lo
recomiendo por costo en el hot path.

**Test:** el harness propio cubre exactitud para potencias de dos, cota de
error y monotonía.

---

## AC1-03 (Baja) Escritura final perdida al cerrar una sesión del loop

**Naturaleza:** INFERENCIA de carrera (ventana pequeña, no reproducida).

**Evidencia:** `src/stratum.c:1580-1599` (`loop_session_close`): hace
`loop_flush` "best effort", `sp_ev_del`, y `session_unlink_and_release`. Si el
broadcaster (`src/stratum.c:239-269`) agrega datos a `s->out` después de ese
último flush (tiene una referencia, así que `s` sigue vivo), la sesión ya no
está en `L->sessions`, nadie volverá a flushear, y `session_free` libera el
buffer: el mensaje se pierde en silencio.

**Impacto:** el último `mining.notify`/error puede no llegar al minero al
desconectarse. Sin impacto de memoria (la referencia mantiene vivo el objeto).

**Fix:** en `session_loop_write`, si `s->unlinked` está puesto, descartar
explícitamente (contabilizar) en vez de encolar; o flushear desde el dueño de
la referencia antes de liberar.

**Test:** difícil de reproducir sin instrumentación; se puede forzar con un
hook en tests del loop.

---

## AC1-04 (Baja) SV2: dificultad aplicada aunque el `SetTarget` no se envíe

**Naturaleza:** HECHO (el orden es visible en el código); impacto INFERENCIA.

**Evidencia:** `src/sv2_session.c:813-851` (`retarget_channel`): actualiza
`ch->difficulty`/`ch->target` (`:829-830`) y recién después codifica y envía
`SetTarget` (`:839-842`). El llamador en `handle_submit` ignora el fallo
(`:714-724`: solo loguea si `retarget_channel == 0`). Si la codificación o el
envío falla, el pool valida con la dificultad nueva (guardada por job,
`:645`) mientras el minero sigue con la vieja.

**Impacto:** shares "válidas" para el minero rechazadas por baja dificultad
hasta el próximo job/notify. No hay corrupción de memoria. Normalmente un
fallo de envío implica sesión rota de todos modos.

**Fix:** revertir `difficulty/target` si el envío falla, o cerrar la sesión
cuando `retarget_channel` falla.

**Test:** unit test con un `outbuf`/fd que fuerce el error de escritura.

---

## AC1-05 (Baja) Busy-wait en el handshake TLS

**Naturaleza:** HECHO (código).

**Evidencia:** `src/tls.c:108-132`: ante `SSL_ERROR_WANT_READ/WANT_WRITE` hace
`continue` sin `poll()`; el deadline usa solo `tv_sec`
(`if (now.tv_sec - start.tv_sec > deadline_s)`, `:115`), o sea vence hasta 1 s
tarde.

**Impacto:** un cliente que abre TCP y no completa el handshake consume CPU en
spin hasta 10 s. Mitigado por el deadline, pero es trabajo evitable en un
listener.

**Fix:** `poll()` sobre el fd con el evento pedido; comparar `timespec` completos.

---

## AC1-06 (Info) Archivo vacío del dashboard no se sirve

**Evidencia:** `src/api.c:859-869`: `st.st_size == 0` pasa el filtro y
`malloc(0)` puede devolver `NULL`, que se trata como error → 404 para un
archivo legítimamente vacío.

**Fix:** tratar `size == 0` como respuesta vacía válida.

---

## AC1-07 (Info) Target cero en `nBits`

**Naturaleza:** HECHO (verificado contra la referencia).

**Evidencia:** `src/crypto.c:139-177`. Para `exp <= 3` el código replica
`SetCompact` de Bitcoin (`mant >>= 8*(3-exp)`) y devuelve `-1` cuando el
resultado es cero (`:156-158`). Bitcoin `SetCompact` devuelve 0 con target cero;
`CheckProofOfWork` también rechaza target cero, así que el rechazo del pool es
más seguro y consistente con consensus.

**Verificación propia (HECHO):** 300 000 `nBits` aleatorios comparados contra
una reimplementación independiente de `SetCompact`: único diferencia, el
rechazo deliberado del target cero. Sin discrepancias de valor.

---

## Lo que se verificó y NO resultó un hallazgo (HECHO)

Para que el informe sea auditable también en lo negativo:

1. **Lifetime y refcount de sesiones** (`src/stratum.c`): `sp_pool_broadcast_job`
   toma referencias bajo `sessions_lock` (`:2410-2429`) y `session_free` solo
   corre con `refs == 0` (`:575-619`); `sp_pool_stop` espera `live_sessions == 0`
   acotado a 120 s (`:2314-2327`) y `main.c` hace `_exit` sin liberar estado si
   no drenó (`main.c:251-270`), evitando UAF por diseño.
2. **Buffer de salida del loop** (`src/stratum.c:193-235`): toda suma de tamaños
   se compara contra el cap de 64 KiB antes de `realloc`/`memcpy`; no hay
   underflow (`out_off <= out_len` se mantiene invariante).
3. **Merkle de la rama del coinbase** (`src/job.c:700-735`): el pairing que
   arranca en `i = 1` es correcto porque el índice 0 es el coinbase.
4. **SV2**: `merkle_count` de un job nunca excede `SP_SV2_MAX_MERKLE`
   (`SP_MAX_MERKLE == SP_SV2_MAX_MERKLE == 32`); `coinb1/coinb2` caben en
   `coinbase_prefix/suffix` (`SP_MAX_CB1 = SP_MAX_CB2 = 1024` ≤
   `SP_MAX_COINBASE = 4096`); los lectores de wire validan `len` contra
   `cap` y contra lo que queda del buffer antes de copiar.
5. **Noise** (`src/sv2_noise.c:1561-1610`): el frame verifica
   `cap >= 6 + length` antes de escribir el payload; el peek de act3 está acotado
   a 96 bytes y consume exactamente lo que decodifica.
6. **Cache de shares** (`src/share.c:100-167`): merkle cacheado por
   `(job_seq, job_id, en2)` y midstate por `(version, merkle, prevhash)`; el
   `prevhash` está incluido (evita el bug de reorg mismo-height).
7. **Sin `strcpy/strcat/sprintf/gets/alloca`**; todos los sitios de
   `malloc/calloc/realloc/strdup` chequean el resultado (41 sitios revisados).
8. **Errores benignamente ignorados**: los `(void)setsockopt/epoll_ctl/json…`
   revisados uno a uno no ocultan fallos recuperables ni dejan recursos tomados.

## Gates ejecutados (worktree `/tmp/opencode/audit-c1`)

| Gate | Comando | Resultado |
|------|---------|-----------|
| Build | `make -j` | **OK** (12 binarios/objetos, `-Wall -Wextra -Werror`) |
| Tests | `make test` | **OK** (unit, fee, prop, sv2_channel, sv2_timeout, dbq, client, rpc_mock, multiport, tls, api, api_contract, api_slow_node, rpc_error, real_node_local, sv2, sv2_interop, dgb_parallel, final_prod_local, db_test) |
| ASan+UBSan+LSan | `make test-asan` | **OK** (todos los binarios y tests Python con `detect_leaks=1`) |
| TSan | `make tsan` | **OK**, 0 reportes de ThreadSanitizer en el log (se grepeó el log: la receta usa `halt_on_error=0`, así que el exit code solo no alcanza) |
| Fuzz | `make fuzz` | **OK** 100 000 iteraciones, seed 1, 0 crashes |
| Fuzz propio largo | `./build/spiral-pool-asan --fuzz 2000000 --seed 20261217` | **OK** 2 000 000 iteraciones, 0 crashes |
| Harness propio | `/tmp/opencode/audit-c1-extra/audit_asan` (ASan+UBSan) | **OK** todas las verificaciones |

Nota sobre TSan: no reportó carreras, pero **no** puede ver dentro de
`libcrypto` (no está instrumentada), por lo que su silencio no refuta AC1-01.

## Tests propios

Harness independiente fuera del repo (`/tmp/opencode/audit-c1-extra/audit_c1_test.c`),
linkeado contra los objetos del proyecto y compilado con ASan+UBSan:

1. `sp_difficulty_to_target` vs cociente exacto con BIGNUM (30 013 casos):
   cota de error relativo, exactitud para potencias de dos, monotonía (200 000).
2. `sp_target_from_bits` vs `SetCompact` de referencia (300 000 `nBits`).
3. Framing Noise sobre `socketpair`: roundtrip en los límites de bloque
   (0, 1, 65519, 65520, 131038, 131039 bytes), segundo frame (avance de nonce),
   rechazo de frame truncado, ciphertext corrupto y frame más grande que `cap`.
4. Decoders SV2: strings de 255 bytes (máximo `b0_255`), rechazo de 256,
   `b0_32` con longitud 33, roundtrip de extended job con 32 merkle paths,
   y rechazo cuando el `cap` de destino es chico.
5. `sp_share_validate`: en2 corto/largo, job inexistente, ntime fuera de
   ventana y exactamente +7200, en2 de 32 bytes, version bits fuera de máscara,
   share target cero.

## Límites del trabajo (honestidad)

- No se probó contra un nodo real ni contra la DB de producción; los tests que
  usan nodo/DB corren contra los mocks/locales que provee el repo.
- El fuzz del repo ejercita los parsers de Stratum y SV2; **no** cubre TLS,
  el loop epoll ni la DB.
- AC1-01 no se reprodujo; es un hallazgo por inspección + documentación de
  OpenSSL, no por crash observado.
- No se afirma ausencia de bugs fuera de lo ejercitado.
