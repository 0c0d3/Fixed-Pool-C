# Revisión experta de operación de pools: Spiral Pool C

- Fecha: 2026-12-17
- Alcance: `src/` (15.991 líneas), `config/config.example.yaml`, `config/test-static.yaml`,
  `docs/`, `dashboard/`, `units/`, y las APIs locales 8090/8091/8092/8096 en **solo
  lectura**. Sin acceso a la DB ni a los YAML de producción (`/etc/spiral-pool-c/*.yaml`
  son 0600 root).
- Método: lectura de código con cita `archivo:línea`, estado operativo real por HTTP, y
  **dos experimentos locales** en `/tmp/opencode/pool-expert` (ver §13).

Las etiquetas de cada recomendación son **Impacto** (A = alto, M = medio, B = bajo) y
**Esfuerzo** (S = horas, M = días, L = semanas).

---

## 0. Veredicto en una página

El pool está bien hecho en validación de shares y en escalabilidad de la tasa de
shares (§11). Lo más riesgoso hoy no es el hashing: es la **cadena del bloque
encontrado** y el **arranque de un ASIC**.

1. **Un bloque encontrado puede no enviarse nunca al nodo** (PR-01/QW-01):
   `sp_job_submit_block` se niega a enviar si el job dejó de ser el actual
   (`src/job.c:1252-1258`), y si el RPC está caído no hay reintento ni persistencia del
   bloque (`src/stratum.c:1107`, `src/sv2_session.c:764`).
2. **Vardiff no protege al ASIC en el arranque** (QW-02/QW-03): está deshabilitado por
   defecto (`src/config.c:1026`) y, aun habilitado, el rate limit de 100 msg/s
   (`src/stratum.c:1349-1365`) cierra la sesión antes del primer retarget. Medido: un ASIC
   de 10 TH/s a dificultad 0.001 produce **2,33 M de shares en el primer segundo** y
   tardaría **~31 minutos** en converger con el factor máximo actual (§13.1).
3. **El hashrate que publica `/api/pools/<id>/stats` es incorrecto** (QW-04): es el
   promedio de vida × dificultad **inicial** (`src/api.c:97-104`), no la dificultad real
   de las shares; el mismo número se escribe en `poolstats` (`src/main.c:225-235`).
4. **`/health` siempre responde ok** aunque no haya nodo ni job (`src/api.c:768-775`), no
   hay `/metrics` Prometheus y no hay watchdog de antigüedad del job: si el nodo se cuelga,
   el pool sigue sirviendo un prevhash viejo y aceptando shares.
5. **El servicio corre como root sin necesitarlo** (`units/spiral-pool-c@.service:8-13`):
   todos los puertos son >1024; solo los permisos de archivos lo justifican.
6. **No hay failover de nodo**: `priority`/`weight` se parsean y se ignoran
   (`src/config.c:885-892`); solo se usa `nodes[0]` (`src/stratum.c:2089`,
   `src/main.c:157`).

---

## 1. Estado operativo observado (APIs locales, solo lectura)

| Puerto | Moneda | Mineros | Shares aceptadas | Dificultad | Altura nodo | Nodo |
|---|---|---|---|---|---|---|
| 8090 | BCH | 0 | 0 | 545.589.073.500 | 982.087 | — |
| 8091 | BTC | 0 | 0 | 134.676.186.573.113 | 980.526 | — |
| 8092 | DGB | **1** | **13.190** | sesión 65.536 | 24.750.992 | `/DigiByte:9.26.7/`, 19 conexiones |
| 8096 | XEC | 0 | 0 | 7.216.086.800 | 980.290 | — |

DGB es el único pool activo: 52,56 TH/s informados contra ~54,39 PH/s de red
(~0,1 % de la red), dificultad de sesión 65.536, ventanas `d1/d5/d15` =
851.968 / 4.259.840 / 14.286.848 con `n1/n5/n15` = 13 / 65 / 218, mejor share
268.267.578 y 5 bloques en DB (4 confirmados + 1 huérfano).

Inconsistencias visibles ya en el API en vivo:

- `/api/pools` y `/api/pools/dgb_mainnet/stats` dicen `blocksFound: 0`
  (`src/api.c:130` usa el contador en memoria, que se resetea al reiniciar),
  mientras `/api/stats` y `/api/pool` dicen `blocksfound: 5` (`src/api.c:377`
  usa el total de la DB).
- `/api/pools/dgb_mainnet/network` devuelve `"hashrate": 0` (`src/api.c:668`)
  aunque el nodo informa `networkhashps` = 5,44e16.
- `poolHashrate` = 52,56 TH/s: correcto **por casualidad**, porque todas las
  shares tienen diff 65.536 = dificultad inicial configurada. Con dos workers a
  dificultades distintas o tras un retarget, el número deja de significar nada
  (ver §5).

---

## 2. Quick wins (esfuerzo S, retorno alto)

| ID | Área | I | E | Qué |
|---|---|---|---|---|
| QW-01 | Pagos | A | S | Enviar el bloque aunque el job ya no sea el actual |
| QW-02 | Dificultad | A | S | `varDiff.enabled` por defecto en 1 y documentarlo |
| QW-03 | Dificultad | A | S | No cerrar la sesión por rate limit durante el ramp-up inicial |
| QW-04 | Stats | A | S | Hashrate real con `d1/d5/d15`, no vida media × diff inicial |
| QW-05 | Observabilidad | A | S | `/health` con chequeos reales; `/live` siempre 200 |
| QW-06 | Seguridad | A | S | Unit systemd con `User=spiralpool` y sandbox |
| QW-07 | Stats | M | S | `networkHashrate` real en `/stats` y `/network` |
| QW-08 | Stats | M | S | `blocksFound` desde la DB, no desde el contador en memoria |
| QW-09 | Dificultad | M | S | No contar shares low-diff para el baneo |
| QW-10 | Protocolo | M | S | Notify `clean=false` después de cada `set_difficulty` |
| QW-11 | Observabilidad | M | S | Loguear shares aceptadas en debug (volumen de log) |
| QW-12 | Observabilidad | M | S | Cachear la clasificación de bloques (RPC por bloque y por request) |
| QW-13 | Seguridad | M | S | Documentar `api_token` y TLS en `config.example.yaml` |
| QW-14 | Operación | M | S | logrotate para `/var/log/spiral-c-<coin>-prod.log` |
| QW-15 | DB | B | S | `connectedpeers` real en `poolstats` (`src/db.c:449` fija `"0"`) |
| QW-16 | Protocolo | M | S | Rechazar `ntime < job.ntime` y alinear `DESIGN.md:103` con el código |

---

## 3. Proyectos (esfuerzo M/L)

| ID | Área | I | E | Qué |
|---|---|---|---|---|
| PR-01 | Pagos | A | M | Pipeline confiable del bloque: persistir, reintentar, reconciliar, madurez |
| PR-02 | Observabilidad | A | M | `/metrics` Prometheus + reglas de alerta + watchdog de job |
| PR-03 | Dificultad | A | M | Vardiff v2: ventana por conteo, ramp-up rápido, sin pin permanente |
| PR-04 | Multi-nodo | A | M | Failover de nodos por prioridad + ZMQ por nodo |
| PR-05 | Stats | M | M | Ventanas por buckets de tiempo (hoy el anillo de 8192 trunca `d15`) |
| PR-06 | Operación | A | M | Retención/particionado de `shares_<pool>` + backup de la DB |
| PR-07 | Protocolo | M | M | Interop SV2 real (Braiins/SRI) y group channels |
| PR-08 | Escalabilidad | M | M | `submitblock` fuera del loop + sharding del set de duplicados |
| PR-09 | Pagos | L | L | PPLNS (solo si se habilitan mineros externos; ver §12) |
| PR-10 | Operación | M | M | Consolidar 4 procesos en 1 (API agregada) o proxy agregador |

---

## 4. Participación y pagos

### 4.1 QW-01 / PR-01: el bloque encontrado puede perderse

**Problema observado.** `sp_job_submit_block` hace una comprobación de "job actual"
antes de armar el bloque:

```
src/job.c:1252    pthread_rwlock_rdlock(&jm->lock);
src/job.c:1253    if (!jm->has_job || jm->gbt == NULL || jm->current.seq != validated->seq ||
src/job.c:1254        strcmp(jm->current.id, validated->id) != 0) {
src/job.c:1256        snprintf(err, errcap, "stale job (no longer current)");
src/job.c:1257        return -1;
```

Si entre la validación de la share y el `submitblock` el hilo principal refresca el
template (mempool, ZMQ, poll de 5-30 s), el bloque **no se envía**. El llamador lo
registra como `pending` (`src/stratum.c:1133-1137`) y nunca lo reintenta. Peor: si el
RPC está caído, ni siquiera se intenta (`src/stratum.c:1107`) y no se guarda el bloque
completo en ninguna parte.

**Propuesta.**
1. Eliminar la comprobación de `seq` para enviar. Un bloque encontrado sobre el
   prevhash del job sigue siendo válido aunque el template haya cambiado de
   transacciones; el nodo decide (`submitblock` devuelve `duplicate`/`inconclusive`
   sin ambigüedad). Si se quiere un guard, comparar `getblockchaininfo.bestblockhash`
   contra `prevhash` del job (no contra `seq`).
2. Persistir `{height, hash, header, coinbase, txs}` (el hex del bloque ya se arma en
   `src/job.c:1303-1322`) en un archivo o tabla `pending_blocks` antes de enviar.
3. Un hilo reintenta con backoff 5 s → 5 min mientras el nodo no responda y marca
   `submitted`/`inconclusive`/`rejected` según la respuesta.
4. Reconciliación: actualizar la fila de `blocks_<pool>` con `confirmations`,
   `reward` y `maturity` (hoy la API siempre devuelve 0: `src/api.c:246-247`), y
   escribir de vuelta el estado que hoy solo se calcula al leer
   (`src/api.c:303-306`).

**Riesgo.** Bajo: `submitblock` es idempotente en la práctica (devuelve
`duplicate`). El riesgo real es el actual: perder un bloque de ~240 DGB.

**Verificación.** Test con RPC mock (ya existe `tests/rpc_mock_test.py`): validar una
share-bloque, forzar `sp_job_manager_refresh` antes del submit y comprobar que el
`submitblock` llega igual; cortar el nodo, encontrar un bloque, levantar el nodo y
comprobar el reenvío.

### 4.2 PR-01: ciclo de vida del bloque y madurez

**Problema observado.** El bloque se registra con `reward = 0.0` y estado puntual
(`src/stratum.c:1168-1170`), la API no calcula confirmaciones
(`src/api.c:246-247`) y la clasificación `confirmed/orphaned` solo se hace para filas
`pending/submitted` (`src/api.c:272-274`), sin persistirse. Un bloque marcado
`orphaned` al enviarse nunca se revisa aunque un reorg lo devuelva a la cadena.

**Propuesta.** Reconciliador periódico (cada 5 min) que, por bloque con
`height > tip - maturity`, consulte `getblock` y actualice
`status`, `confirmations`, `reward`, `maturity_height`. La columna `reward` ya existe
en el schema (`src/db.c:350-354`); falta poblarla con `coinbasevalue` del GBT (guardarlo
en `struct sp_job`, `src/job.h:16-39`).

**Riesgo.** Bajo.

**Verificación.** En regtest: minar un bloque, ver `confirmations` crecer 1..N y
`status=confirmed`; invalidar con `invalidateblock` y ver `orphaned`; reconsiderar y
ver `confirmed` otra vez.

### 4.3 Comisión del pool (fee_address / fee_percent)

**Estado.** Implementada con la misma semántica que el Go de referencia
(`docs/POOL-FEE.md:45-58`): salida separada con truncamiento, antes de los outputs
obligatorios. Hallazgos:

- `config/config.example.yaml` **no** documenta `fee_address` ni `fee_percent`
  (tampoco `api_token`, `rateLimit`, `ioThreads`, `maxConnectionsPerIP`,
  `port_tls`/`tls`): un operador no descubre las claves sin leer `src/config.c`.
- En la config actual `fee_address == address`, así que la comisión no tiene efecto
  económico (`docs/POOL-FEE.md:82-88`). Decidir: o se cobra a una wallet separada o se
  documenta que es 0 efectivo.
- Si `fee_percent > 0` y el fee es válido, el minero recibe el 99 % y no hay registro
  contable de esa comisión (ni tabla ni campo). Para auditoría conviene guardar el
  monto del fee por bloque.

**Propuesta.** Documentar las claves en el ejemplo; añadir `fee_value` a la fila del
bloque; decidir política de fee antes de abrir el pool a mineros externos.

**Riesgo.** Bajo. **Verificación.** `tests/fee_test.c` ya cubre el split; extenderlo
con el valor guardado.

### 4.4 El trabajador no identifica una dirección de pago

**Problema observado.** `mining.authorize` guarda `worker` como texto libre
(`src/stratum.c:784-786`) y el API informa siempre la dirección del operador
(`src/api.c:682-683`). En SOLO no hace falta, pero es el prerrequisito de cualquier
esquema que pague a terceros (§12).

**Propuesta.** Si se va a PPLNS: parsear `address.worker` en authorize, validar con
`sp_address_to_script` (`src/job.h:97-101`) y crear `miners` por dirección. No hacerlo
mientras sea SOLO de un solo operador.

---

## 5. Ajuste de dificultad (vardiff)

### 5.1 QW-02: vardiff deshabilitado por defecto

**Problema observado.** `src/config.c:1026`: `coin->vardiff_enabled = 0`. Solo
`config.example.yaml:53-58` lo habilita, y solo para XEC. Cualquier moneda nueva que no
repita esa sección queda con dificultad fija para siempre.

**Propuesta.** Default en 1 con `minDiff`/`maxDiff` sensatos por moneda
(`minDiff` ≥ `initial`, `maxDiff` acotado por el target de red para no aceptar shares
más fáciles que la red). Documentar que `initial` debe elegirse para el minero más
débil esperado.

**Riesgo.** Un `minDiff` demasiado bajo y `maxDiff` enorme permiten abuso de CPU;
el rate limit y `maxConnections` siguen acotando.

**Verificación.** Test de sesión: con vardiff default, 100 shares a dificultad fija
deben producir al menos un `mining.set_difficulty`.

### 5.2 QW-03: rate limit mata la sesión antes del primer retarget

**Problema observado.** El límite es de mensajes por segundo por sesión
(`src/stratum.c:1349-1365`) y al excederlo hace `send_error` + `closing = 1`. Vardiff
solo se evalúa tras 4 shares, 10 s de historia y **60 s** desde el primer share
(`src/vardiff.c:67-77`), con factor máximo 2 por retarget
(`src/vardiff.h:7-8`).

Medido (§13.1): 10 TH/s con `initial: 0.001` produce ~2,33 M shares en el primer
segundo; con el límite de 100 la sesión muere a los ~100 mensajes. Aun subiendo el
límite, la convergencia a la dificultad correcta tarda ~31 min, y durante ese tiempo
el pool valida ~2,3 M shares/s (~4 cores a 1,67 µs/share, `docs/EHS-DESIGN.md:72`).

**Propuesta.**
1. No cerrar la sesión durante los primeros N retargets: bajar la dificultad efectiva
   (o descartar shares) en vez de desconectar, o permitir un rate limit de arranque
   temporal.
2. Retarget temprano por conteo: si en la ventana actual llegaron más de
   `4 × retarget_time / target_time` shares, retargetear ya (sin esperar
   `retarget_time`).
3. Factor adaptativo en el arranque: hasta ×16/×64 cuando la relación shares
   observadas/esperadas sea > 8 (hoy el clamp es ×2, `src/vardiff.h:8`).
4. Evaluar una subida de `initial` por defecto (p. ej. 1.0) y bajar, en lugar de
   arrancar en 0.001 y subir.

**Riesgo.** Cambios bruscos de dificultad provocan rechazos `23` de shares en vuelo;
la ventana de gracia es de 60 s (`src/stratum.c:470-480`) y hay que no banear por eso
(QW-09).

**Verificación.** Con `tests/loadgen.c` a 10.000 shares/s, `rateLimit: 100`, vardiff
on: cero desconexiones y dificultad convergida (±20 %) en < 60 s. Medir con el
anillo de muestras (`n1/n5`) la mejora.

### 5.3 QW-09: shares low-diff cuentan para el baneo

**Problema observado.** `src/stratum.c:1029-1034` incrementa `invalid_count` con
cualquier `rc != 0`, incluido 23 (low difficulty) y 21 (job not found/stale), y banea
la IP al llegar a `invalidSharesThreshold` (default 10). Con un retarget reciente, un
firmware que aplica la dificultad tarde, o un minero lento, se puede banear una IP
honesta durante 600 s.

**Propuesta.** No contar `rc == 23` ni `rc == 21` para el baneo; mantener un contador
aparte de shares low-diff con umbral mucho más alto, o banear solo por shares
malformadas (20/22) y errores de protocolo.

**Riesgo.** Un minero mal configurado puede enviar low-diff para siempre; el rate
limit lo acota.

**Verificación.** Test: subir la dificultad ×2 y enviar 20 shares a la dificultad
vieja; la sesión sigue viva y no hay ban.

### 5.4 PR-03: vardiff v2 y métricas para afinarlo

**Problema observado.** El algoritmo es una EMA (α = 0,3) del intervalo entre shares
aceptadas (`src/vardiff.c:58-64`, `src/vardiff.h:6`): con 4-10 muestras tiene alta
varianza (el intervalo de una Poisson es exponencial), no usa shares rechazadas y no
distingue "minero rápido" de "minero que dejó de enviar". No hay métricas por sesión
expuestas (solo el log `vardiff session=... old=... new=... interval=...`,
`src/stratum.c:1087-1089`).

**Propuesta.** Retarget por conteo de shares en ventana fija (más robusto que la EMA
de intervalos), con histéresis (±25 %) y clamp. Exponer por sesión en el API:
`difficulty`, `shares/s` en ventana, `target`, `retargets`, `time_to_target`. Guardar
en DB una fila por retarget para analizar después. Agregar un test con `loadgen` que
verifique convergencia desde dificultades 1e-9 y 1e9.

**Riesgo.** Un vardiff más agresivo aumenta retargets y mensajes; acotar a 1 retarget
cada 10 s.

**Verificación.** Repetir el experimento de §13.1 con el algoritmo nuevo;
comparar `time_to_target` y desconexiones.

### 5.5 QW-10: `set_difficulty` sin job nuevo

**Problema observado.** `send_set_difficulty` (`src/stratum.c:482-499`) no envía un
`mining.notify` después. Varios firmwares aplican la nueva dificultad recién en el
próximo job; hasta entonces envían a la dificultad vieja y el pool los acepta por la
gracia de 60 s (`src/stratum.c:951-955`). Si en 60 s hay dos retargets, las shares
del primero quedan fuera de la gracia y se rechazan.

**Propuesta.** Tras `set_difficulty`, enviar un `notify` con el job actual y
`clean=false` (barato: ~100 bytes). Lo mismo en SV2: `SetTarget` + `NewMiningJob`
(ya documentado en `docs/DESIGN.md:236`).

**Riesgo.** Ninguno; es un mensaje más.

**Verificación.** `tests/client_test.py` con un cliente que simule un firmware que
solo cambia dificultad al ver notify.

### 5.6 Prioridad de la dificultad manual

**Estado.** `mining.suggest_difficulty` (`src/stratum.c:1261-1283`) y `d=` en el
password (`src/stratum.c:777-799`) fijan `difficulty_overridden = 1` y **desactivan
vardiff para toda la sesión** (`src/stratum.c:1079`). `suggest_difficulty` solo se
honra si `allowMinerOverride` es true.

**Comentario.** La precedencia manual-sobre-vardiff es correcta, pero:
- Muchos mineros envían `suggest_difficulty` al conectar como sugerencia, no como
  fijación; quedan pinneados para siempre (hasta reconectar).
- No hay límite por hashrate: un minero puede fijar `vardiff_min` (0,0001) y enviar
  shares triviales a 100/s.
- No hay forma de despinnear por API ni por timeout.

**Propuesta.** Tratar `suggest_difficulty` como piso temporal (aplicarlo y re-habilitar
vardiff tras N minutos), mantener `d=` como pin explícito, y exponer en el API qué
sesiones están pinneadas. Si se quiere un pin administrable, agregar un endpoint.

**Riesgo.** Cambiar el comportamiento que espera un minero que pide dificultad fija;
mitigar con un `difficultyMode` configurable (`respect`, `hint`, `ignore`).

**Verificación.** Test: sesión que envía suggest 1024 y luego 10 shares lentas;
comprobar retarget posterior en modo `hint` y no en modo `respect`.

---

## 6. Estimación de hashrate y estadísticas

### 6.1 QW-04: hashrate de `/stats` mal calculado

**Problema observado.**

```
src/api.c:100-103   double sps = pool_shares_per_second(pool, st);
                    double diff = pool->coin->initial_difficulty > 0 ? ... : 1.0;
                    return sps * diff * 4294967296.0;
src/api.c:94        return (accepted + rejected) / (now - started);
```

Usa el promedio de vida (incluye rechazadas), la dificultad **inicial** de config y no
la dificultad a la que se validaron las shares. El mismo cálculo se escribe en
`poolstats` (`src/main.c:225-235`). En cambio `/api/pool` sí usa las ventanas de
dificultad (`src/api.c:361-363`). En producción ambos coinciden solo porque hay un
worker a diff fijo 65.536 = inicial.

**Propuesta.** Calcular `shares/s` y hashrate desde las ventanas `d1/d5/d15`
(suma de `difficulty` de shares aceptadas / ventana × 2^32) y usar el mismo valor en
`poolstats`. Para múltiples workers con dificultades distintas la suma de
dificultades es la única estimación correcta (cada share vale `diff × 2^32` hashes
esperados).

**Riesgo.** Ninguno; cambian números que hoy son ruido.

**Verificación.** Dos workers simulados a diffs 512 y 4096: el hashrate debe ser la
suma ponderada, independiente de `initial_difficulty`.

### 6.2 PR-05: el anillo de 8192 muestras trunca las ventanas

**Problema observado.** `SP_SHARE_SAMPLES` = 8192 (`src/stratum.h:25`) y las ventanas
se calculan recorriendo ese anillo (`src/stratum.c:2459-2486`); el divisor es siempre
60/300/900 s aunque el anillo cubra menos. A 100 shares/s (el rate limit actual) el
anillo cubre 82 s: `d15` sería en realidad una ventana de 82 s dividida por 900, es
decir, un hashrate 11× menor, sin aviso. A 3.550 shares/s (1 EH/s a diff 65536) cubre
2,3 s. En producción DGB (0,24 shares/s) sobran muestras, pero el problema aparece al
escalar o con mineros rápidos.

**Propuesta.** Acumuladores por buckets de tiempo (p. ej. 900 buckets de 1 s por
ventana, o 60 de 15 s) actualizados al aceptar la share, con lectura O(buckets); o
guardar el span cubierto y normalizar por él. Alternativa sin memoria: calcular las
ventanas largas desde `shares_<pool>` en la DB (ya se escribe cada share,
`src/stratum.c:1098-1103`) y dejar en memoria solo 1m/5m.

**Riesgo.** Bajo (precisión de estadística).

**Verificación.** Test unitario: generar N shares con timestamps conocidos y
comparar la ventana calculada con la integral exacta.

### 6.3 Ventanas largas falsas y workers

**Problema observado.** `hashrate1hr/6hr/1d/7d` son copias de 15m
(`src/api.c:364-365`, `437-440`); por worker, `hashrate1m..1hr` son todas la misma
estimación (`src/api.c:570-573`). Con minado SOLO y shares espaciadas, 15 m puede
tener 9 shares (medido en DGB): ruido de ±33 %.

**Propuesta.** Añadir ventanas 1h/6h/24h desde `poolstats` en DB (se escribe cada
60 s, `src/main.c:214-237`), no desde memoria. Etiquetar las estimaciones cortas como
tal en el API.

**Verificación.** Comparar `hashrate1hr` del API contra la media de `pool_hashrate`
en `poolstats` de la última hora.

### 6.4 QW-07/QW-08: campos faltantes o inconsistentes

- `/api/pools/<id>/stats` → `networkHashrate: 0` (`src/api.c:128`), aunque
  `sp_pool_node_info` ya trae `networkhashps` (`src/stratum.c:867-869`).
- `/api/pools/<id>/network` → `hashrate: 0` (`src/api.c:668`).
- `blocksFound` desde memoria (`src/api.c:130`) vs DB (`src/api.c:377`).
- `blockReward`, `poolEffort` siempre 0 (`src/api.c:131-132`): el esfuerzo se puede
  calcular ya con las ventanas (`sum diff desde el último bloque / network diff`) y
  el reward con el coinbasevalue del GBT.
- `workers` cuenta conexiones TCP, no mineros autorizados (`src/stratum.c:2526`,
  `src/api.c:146`).

**Propuesta.** Poblar los cinco campos desde `node_info`, la DB y el job; contar
`workers` como sesiones con `authorized` seteado.

**Verificación.** `tests/api_contract_test.py` extendido con estos campos no nulos
en un pool con un minero conectado.

### 6.5 QW-12: clasificación de bloques con RPC por request

**Problema observado.** `classified_block_status` llama a `getblockhash` por cada
fila `pending/submitted` en **cada** request a `/api/pool` y `/api/blocks`
(`src/api.c:256-285`, `269-276`). Con 200 filas y nodo lento son hasta 200 RPC
secuenciales con timeout de 20 s cada uno; el API tiene solo 4 hilos
(`src/api.c:24`), así que 4 consultas concurrentes lo dejan sin servicio minutos.

**Propuesta.** Cachear la clasificación por hash (TTL 60 s), reconciliar solo bloques
con `height > tip - maturity` y escribir el resultado en la DB (PR-01) para que el
API lea un estado ya calculado.

**Riesgo.** Un estado cacheado puede quedar viejo durante un reorg; el TTL lo acota.

**Verificación.** `tests/api_slow_node_test.py` (ya existe) midiendo latencia de
`/api/pool` con nodo que responde en 5 s y 50 bloques en DB.

### 6.6 Shares rechazadas no se persisten

**Problema observado.** `sp_db_record_share` se llama solo después de aceptar
(`src/stratum.c:1098`); las rechazadas solo incrementan contadores
(`src/stratum.c:1017-1028`). No hay forma de investigar rechazos (motivo, worker,
job, dificultad) después.

**Propuesta.** Insertar también las rechazadas con `source`/motivo (o una tabla
`rejected_shares`) y un contador por motivo en el API. Es barato porque la cola async
absorbe los picos (`docs/DESIGN.md:139-149`).

**Verificación.** Tras un retarget, contar rechazos 23 en DB = contador del API.

---

## 7. Protocolo y compatibilidad

### 7.1 Lo que ya está bien

- V1 completo: subscribe/authorize/notify/submit/configure/suggest/ping/extranonce
  (`src/stratum.c:1316-1339`), version rolling BIP310/320 con máscara efectiva que
  excluye bits del daemon (`src/stratum.c:1226-1252`), extranonce1 único de 4 bytes +
  en2 de 8 por defecto (`src/stratum.c:704-716`).
- SV2 Noise NX con canales standard/extended (`docs/DESIGN.md:193-227`), incluido
  `SetExtranoncePrefix`.
- TLS 1.2/1.3 con deadline de handshake (`src/tls.c:54-59`, `91-135`).
- Duplicados: ack sin doble crédito y notify de trabajo fresco (`src/stratum.c:1044-1066`).

### 7.2 QW-16: ventana de `ntime`

**Problema observado.** El código acepta `ntime` en `[job.ntime - 7200, job.ntime +
7200]` (`src/share.c:221-222`), mientras `docs/DESIGN.md:103` documenta
`[job.ntime, job.ntime + 7200]`. Un minero que rola `ntime` hacia atrás puede encontrar
un bloque con `ntime` por debajo del MTP del nodo: la share se acepta y el bloque se
rechaza en `submitblock` (pérdida real).

**Propuesta.** Rechazar `ntime < job.ntime` (código 20, "Invalid ntime") o clamar a
`max(job.ntime, min(ntime, now + 7200))`. Actualizar la doc.

**Riesgo.** Muy bajo; algunos firmwares rolan ntime hacia abajo (raro).

**Verificación.** Test unitario con `ntime = job.ntime - 1` → rc 20.

### 7.3 PR-07: interop SV2 real

**Problema observado.** El soporte SV2 está implementado y probado contra clientes de
test propios (`tests/sv2_*`), pero `docs/DESIGN.md:187-189` reconoce que no se probó
con firmware real, y `docs/CUTOVER.md:147-150` explica que Braiins rechazará el
certificado si no se puede configurar la authority key.

**Propuesta.** Probar con SRI (implementación de referencia) y con un firmware que
permita authority key; si ninguno la permite, un group channel no ayuda: el problema
es la confianza del certificado. Documentar el flujo de distribución de la authority
pubkey a los mineros (hoy se imprime a mano, `docs/CUTOVER.md:141-145`).

**Verificación.** Una sesión SV2 real con un minero SRI en la red pública de prueba
del túnel, con shares aceptadas.

### 7.4 Rate limit SV2 hardcodeado

**Problema observado.** V1 usa `coin->rate_limit` (`src/stratum.c:1354`) pero SV2
tiene 200 fijo (`src/sv2_session.c:1135`).

**Propuesta.** Usar `coin->rate_limit` también en SV2 (con un mínimo propio del framing
binario).

**Verificación.** Config `rateLimit: 10` y cliente SV2 de test que exceda → error.

### 7.5 Mineros populares

El diseño V1 es estándar y debería funcionar con Antminer/WhatsMiner/Avalon/Braiins OS.
Puntos de fricción concretos a probar en banco:
- Antminer: espera `mining.set_difficulty` antes del primer `notify` (hoy se envía en
  ese orden, `src/stratum.c:733-741`, correcto) y suele mandar `mining.configure`.
- WhatsMiner: usa `mining.extranonce.subscribe` y espera `mining.set_extranonce` si se
  ackea; hoy se ackea sin enviarlo nunca (`src/stratum.c:1180-1182`).
- Braiins OS+: negocia version-rolling y `mining.ping` (soportados).
- Avalon: algunos firmwares requieren `en2` de 4 bytes; el default es 8
  (`src/config.c:1025`) y es configurable.

**Propuesta.** Matriz de interop en `docs/` con firmware + método + resultado, y un
test de cliente que emule los mensajes de cada marca (ya hay `tests/client_test.py`).

---

## 8. Operación y observabilidad

### 8.1 QW-05: `/health` siempre ok

**Problema observado.** `src/api.c:768-775` devuelve `{"status":"ok"}` sin mirar
nada más. Verificado en sandbox: sin nodo y con template estático responde ok
(§13.2). Si el nodo se cae, `/health` sigue en ok y un monitor externo no se entera.

**Propuesta.** Separar:
- `/live` (liveness): 200 siempre que el proceso responda (para systemd).
- `/health` (readiness): 503 con `{"status":"degraded","reasons":["rpc_down"|
  "job_stale_120s"|"db_down"|"no_zmq"]}`.
- `/ready`: alias de `/health` para balanceadores.

**Riesgo.** Monitores existentes que esperan 200 podrían alertar durante un reinicio
del nodo; por eso `/live` se mantiene.

**Verificación.** Parar el nodo → `/health` 503 con motivo; `/live` 200.

### 8.2 PR-02: sin métricas Prometheus ni watchdog de job

**Problema observado.** No existe `/metrics` (solo JSON, `src/api.c:621-776`). El
main loop loguea fallos de GBT y sigue (`src/stratum.c:2388-2392`), pero nadie marca
`rpc_ok = 0` ni corta la entrega de trabajo: si el nodo se cuelga, los mineros siguen
hasheando el prevhash viejo y todas las shares se aceptan contra el job viejo
(`job_id` coincide, `src/share.c:206-210`). Un bloque encontrado sería huérfano.

**Propuesta.**
1. `/metrics` en formato texto Prometheus con: `sp_shares_total{result="accepted|
   stale|low_diff|invalid|duplicate"}`, `sp_blocks_found_total`, `sp_sessions`,
   `sp_share_rate`, `sp_job_age_seconds`, `sp_rpc_up`, `sp_rpc_latency_seconds`,
   `sp_db_queue_depth`, `sp_db_dropped_total`, `sp_best_share_difficulty`.
2. Watchdog en el main loop: N fallos consecutivos de GBT (p. ej. 3) → `rpc_ok = 0`,
   log ERROR, métrica, y opcionalmente `closing` de sesiones o un notify con
   `clean=true` y un job de "alto" para que los mineros no gasten hashrate.
3. Reglas de alerta de ejemplo (Alertmanager): `sp_job_age_seconds > 90`,
   `sp_rpc_up == 0` 2 min, `rate(sp_shares_total{result="accepted"}[15m]) == 0` con
   sesiones > 0, `sp_db_dropped_total` creciendo.

**Riesgo.** Cortar sesiones por un falso positivo de RPC; usar umbrales y solo marcar
`degraded` primero.

**Verificación.** `curl /metrics | promtool check metrics`; test que congela el mock
RPC y comprueba `sp_job_age_seconds` creciendo y alerta.

### 8.3 QW-11: volumen de log

**Problema observado.** Cada share aceptada se loguea a INFO
(`src/stratum.c:1072-1075`). A 0,19 shares/s son ~16 k líneas/día; a 3.550
shares/s (1 EH/s) son ~300 M líneas/día. El logger escribe a stderr con mutex global
(`src/log.c:168-199`) y la rotación se delega a journald/logrotate
(`RESULT.md:39`), pero no hay configuración de logrotate en el repo.

**Propuesta.** Loguear shares aceptadas en DEBUG y mantener INFO para bloques, best
share (cuando sube > 10 %), retargets y errores. Alternativa: muestreo 1/N configurable.
Además, entregar `units/spiral-pool-c.logrotate` (`daily`, `rotate 14`, `compress`,
`copytruncate` o `postrotate` con señal) o usar journald con `SystemMaxUse`.

**Verificación.** Correr 1 h con loadgen y medir líneas/MB por share.

### 8.4 PR-06: backup de la DB y retención

**Problema observado.** No hay backup continuo de la DB en el repo (solo el backup de
config previo al cutover, `docs/CUTOVER.md:43-45`). `shares_<pool>` crece sin límite:
a 0,19 shares/s son ~1,6 M filas/mes por moneda; a 1 EH/s, ~300 M filas/día. El código
no tiene retención ni particionado (`src/db.c:257`, `301-311`).

**Propuesta.**
1. `pg_dump -Fc` diario + retención 30 días + copia fuera del host; probar restauración
   trimestral. Tablas críticas: `blocks_<pool>`, `miners`, `poolstats`; `shares_<pool>`
   es recreable pero conviene conservarla.
2. Particionado mensual de `shares_<pool>` por fecha, con `DROP PARTITION` como retención
   (el schema Go ya tiene índice por fecha; ver docs/DB-COMPAT.md).
3. Documentar RPO/RTO: hoy un crash pierde el último lote async
   (`docs/DESIGN.md:146-148`); los bloques se escriben sincrónicamente.

**Riesgo.** Un `DROP` mal hecho borra historial; hacerlo por partición, no por DELETE.

**Verificación.** Restaurar un dump en un cluster de test y correr el pool contra él.

### 8.5 HA y redundancia

**Problema observado.** Un proceso por moneda sin standby; `Restart=always`
(`units/spiral-pool-c@.service:9-10`) cubre el crash pero no el cuelgue; no hay
`WatchdogSec`. El API vive en el mismo proceso que el pool: un reinicio del pool
tira el panel.

**Propuesta.** Corto plazo: `WatchdogSec=30` + `sd_notify` en el loop principal (o un
`ExecStartPost`/healthcheck externo), y separar el panel/API pública en un proceso
proxy si se necesita disponibilidad. HA activa/activa no se justifica para un pool
SOLO de un operador: el costo de dos instancias con el mismo job/DB supera el
beneficio; un standby frío con el mismo YAML es suficiente.

**Verificación.** `kill -STOP` del proceso → systemd lo reinicia por watchdog.

### 8.6 Dashboard

`dashboard/dashboard.html` es mínimo y consume `/api/pools` cada 5 s; no muestra
bloques, workers, ni alertas. El panel Python sigue siendo el "completo"
(`docs/CUTOVER.md:152-161`). Propuesta: agregar una vista de bloques (altura, estado,
confirmaciones, reward) y de workers (dificultad, shares/s, última actividad) una vez
que el API exponga esos campos (§6.4, PR-01).

---

## 9. Seguridad operativa

### 9.1 QW-06: systemd como root

**Problema observado.** `units/spiral-pool-c@.service:8-13` no fija `User=`, así que
corre como root; el comentario justifica root por configs 0600 y los puertos
3333-3336/6333-6336, que en Linux son **no privilegiados** (>1024). Solo los permisos
de archivos exigen root.

**Propuesta.**

```ini
[Service]
User=spiralpool
Group=spiralpool
NoNewPrivileges=yes
ProtectSystem=strict
ProtectHome=yes
PrivateTmp=yes
PrivateDevices=yes
ReadWritePaths=/var/lib/spiral-pool-c /var/log
RestrictAddressFamilies=AF_INET AF_INET6 AF_UNIX
CapabilityBoundingSet=
AmbientCapabilities=
LockPersonality=yes
MemoryDenyWriteExecute=yes
RestrictSUIDSGID=yes
ProtectKernelLogs=yes
ProtectKernelTunables=yes
ProtectControlGroups=yes
UMask=0077
WatchdogSec=30
```

Y `chown root:spiralpool` + `chmod 0640` para `/etc/spiral-pool-c/*.yaml`,
certificados y claves SV2 (el script de cutover ya sabe hacerlo,
`docs/CUTOVER.md:85-102`). `MemoryDenyWriteExecute` puede chocar con libmicrohttpd u
OpenSSL en algunos kernels: probarlo en staging antes.

**Riesgo.** Medio: si el YAML de producción tiene rutas fuera de `ReadWritePaths`
(pidfile en `/var/lib/spiral-pool-c`, log en `/var/log`), el servicio no arranca.
Verificar en el host antes de aplicar.

**Verificación.** `systemd-analyze security spiral-pool-c@dgb.service` (puntaje),
y un arranque completo con minero en staging.

### 9.2 QW-13: token del API opcional y no documentado

**Problema observado.** `api_token` es opcional y no aparece en
`config/config.example.yaml`; `token_ok` acepta `X-API-Key` o `Bearer` con
`CRYPTO_memcmp` (`src/api.c:904-926`), lo cual está bien. El bind por defecto es
127.0.0.1 (`src/config.c:661`), pero el panel público (dgbsolo) requiere exponerlo:
si se publica el API completo quedan abiertos `/api/users`, `/api/blocks` y todo el
resto.

**Propuesta.**
1. Documentar `api_token` en el ejemplo y generar uno en los scripts de instalación.
2. Si hay panel público, exponer solo un subconjunto de lectura (`/api/pools`,
   `/api/stats`, `/api/blocks`) sin token y dejar el resto con token, detrás de un
   reverse proxy con TLS.
3. Mantener 127.0.0.1 y usar proxy (nginx/caddy) en vez de bindear 0.0.0.0.

**Verificación.** `curl` sin token a `/api/pools` → 401 cuando el subconjunto privado
está protegido; `/health` y estáticos siguen abiertos.

### 9.3 Certificados y claves

- TLS de stratum: cert/key obligatorios si `port_tls > 0` (`docs/DESIGN.md:69-70`);
  mínimo 1.2 por defecto, 1.3 configurable (`src/tls.c:56-59`); no hay recarga en
  caliente (reiniciar). Agregar monitoreo de expiración (alerta a 30 días) y un
  procedimiento de rotación documentado.
- Claves SV2 en `stratum_v2_key_dir`, 0600 si se crean (`docs/DESIGN.md:222-223`).
- Secretos en memoria: se wipean al salir (`src/config.c:1544-1557`). No hay secretos
  por línea de comandos: solo `-config`. Bien.

### 9.4 Puertos y firewall

Todos los listeners son TCP; el API por defecto en loopback. Documentar la matriz de
puertos por moneda (`docs/CUTOVER.md:18-23`) y que 6333+ (SV2) y 3443+ (TLS) deben
quedar expuestos solo si se usan.

---

## 10. Multi-moneda y multi-nodo

### 10.1 PR-04: no hay failover de nodo

**Problema observado.** `priority`/`weight` se parsean (`src/config.c:885-892`) pero
nunca se usan: el pool solo abre `nodes[0]` (`src/stratum.c:2089`) y solo suscribe
el ZMQ de `nodes[0]` (`src/main.c:157-165`). El cliente RPC reconecta por llamada
(`src/rpc.c:485`), así que si el nodo vuelve, se recupera; si el nodo muere, no pasa a
`nodes[1]`.

**Propuesta.** Lista ordenada por `(priority, weight)`, estado por nodo
(`up/down/last_error`), y selección: GBT/submitblock por el primero sano, failover
ante error de transporte (no ante un rechazo de `submitblock`), retry en backoff y
vuelta al primario cuando se recupere. ZMQ: suscribir el endpoint del nodo activo (o
todos, ignorando duplicados). Exponer `node_active` y `node_up` en `/metrics`.

**Riesgo.** Dos nodos en distinto tip durante un reorg: usar el nodo que respondió el
último GBT para `submitblock` del job derivado de ese template (guardar `node_id` en
`sp_job`).

**Verificación.** En regtest: dos nodos, matar el primario, comprobar que el pool
sigue minando con el secundario y que el submit va al nodo correcto.

### 10.2 Poll de template vs ZMQ

**Problema observado.** El poll usa `job_rebroadcast_s` como intervalo
(`src/main.c:209-213`): 30 s por defecto, 5 s en el ejemplo DGB. La misma variable es
también el intervalo de rebroadcast. Cuando llega `hashblock`, `sp_pool_refresh_job`
puede ejecutarse antes de que el nodo haya conectado el bloque y devolver "unchanged",
perdiendo el aviso y esperando hasta 30 s más (`src/main.c:79-86`,
`src/job.c:1177-1201`).

**Propuesta.** Separar `poll_interval` (5 s con ZMQ, 30 s sin ZMQ) de
`rebroadcast_interval` (30 s); ante `hashblock`, reintentar GBT a 0,2/1/3 s hasta ver
cambio de prevhash. Guardar `prevhash` y comparar con `getbestblockhash`.

**Riesgo.** Más llamadas RPC (720/h a 5 s); el nodo local lo absorbe.

**Verificación.** Log del tiempo entre `zmq hashblock` y `notify child job` < 1 s
aunque el nodo tarde en actualizar el tip (simular con `-regtest` y un delay).

### 10.3 Multi-moneda

**Problema observado.** La arquitectura soporta `SP_MAX_COINS 16` en un proceso
(`src/config.h:10`) y `api.c` itera `pool_count` (`src/api.c:629-636`), pero el deploy
actual corre un proceso por moneda con un API por moneda (`docs/CUTOVER.md:18-28`):
no hay vista agregada y el panel debe consultar 4 puertos. `algorithm_for` devuelve
siempre `sha256d` (`src/api.c:35-39`).

**Propuesta.** Consolidar en un proceso con 4 monedas (mismo YAML por moneda fusionado) o poner un proxy agregador delante de los 4 APIs. Para monedas nuevas: checklist documentado (símbolo, pool_id, puerto, prefijos base58/cashaddr en `src/job.c:340-410`, reglas GBT en `src/job.c:528-544`, y witness sí/no en `src/job.c:14-20`). Solo sha256d: otra familia de algoritmo requiere un validador nuevo en `src/share.c`.

**Riesgo.** Consolidar cambia los scripts de cutover y el blast radius: un crash tira las 4 monedas. Recomendado solo si se quiere un panel único.

**Verificación.** `make test` con un YAML de 4 monedas (`tests/multiport_test.py` ya usa dos).

---

## 11. Escalabilidad

Lo medido en `docs/EHS-DESIGN.md:74-100` es sólido: 35.200 shares/s por loop,
87.700 shares/s con 4 loops (2,9 cores), equivalente a ~10-25 EH/s a diff 65.536 en
tasa de shares. Lo que falta para sostener ese número en producción:

1. **`submitblock` bloquea el hilo del loop** mientras dura el RPC
   (`docs/EHS-DESIGN.md:242-245`): con un bloque encontrado, ese loop deja de validar
   shares hasta que el nodo responda (timeout 20 s, `src/rpc.c:283`). Con QW-01/PR-01
   conviene mover el envío a un hilo dedicado con el snapshot del job.
2. **Set de duplicados global con mutex** (~60 ns/share, `docs/EHS-DESIGN.md:159-163`):
   shardear por bucket mantiene la semántica y elimina el punto único.
3. **Snapshot de job de 9,6 KB por share** (`docs/EHS-DESIGN.md:160-161`): cachear por
   `job->seq` (rcu o doble buffer) en vez de copiar bajo rwlock.
4. **Escritura en DB**: la cola async descarta cuando se llena
   (`docs/DESIGN.md:139-149`); a EH/s hay que muestrear shares para la DB en vez de
   persistir todas (o particionar y aceptar el volumen con PR-06).
5. **Rate limit por sesión**: 100 msg/s = 28,1 PH/s a diff 65.536
   (`src/stratum.c:1349-1351`); para 1 EH/s en una sesión hacen falta ~3.550/s. Subir
   el default acorde al vardiff (QW-03).
6. **TLS y SV2 siguen con hilo por conexión** (`docs/EHS-DESIGN.md:182-192`): si la
   mayoría de los mineros usa TLS, la escala cambia de modelo; medirlo antes de
   afirmar EH/s con TLS.

---

## 12. ¿Conviene soportar PPLNS/FPPS? Qué implicaría

**Estado actual.** Es SOLO puro: el coinbase paga directamente a `coin->address`
(`src/job.c:1083-1100`) con fee opcional. No hay ledger por minero, ni balance, ni
pagos, ni madurez: el trabajo de pagos que existe es el registro de shares
(`src/db.c:240-312`) y el de bloques (`src/db.c:314-387`).

**PPLNS (pay-per-last-N-shares).** Implicaría:

1. Coinbase a la wallet del pool (no a la del minero) y comisión real.
2. Ledger por ronda: ventana móvil de shares ponderadas por dificultad (la tabla
   `shares_<pool>` ya tiene `difficulty`, `miner`, `worker` y fecha → se puede calcular
   desde la DB sin cambiar el schema).
3. Madurez y reorgs: saber cuándo un bloque es gastable (100 confirmaciones en DGB/BTC/BCH,
   verificar XEC) y revertir si hay reorg → hoy no existe (PR-01).
4. Motor de pagos: armado de tx con múltiples salidas, selección de UTXOs, fee
   estimation, dust, consolidación, y hot wallet con claves y backups.
5. Reconciliación y auditoría: ledger de créditos/débitos, estado por payout,
   API de balances, y disputas.
6. Riesgo legal/contable: custodia de fondos de terceros cambia la naturaleza del
   proyecto.

**FPPS** agrega encima: pagar el valor esperado por share aunque el bloque tarde,
reserva de riesgo, precio del reward (sin oráculo de precio se puede usar el reward del
template), y pagos más frecuentes (costo on-chain). Es un producto financiero más que
una feature del pool.

**Recomendación.** No implementarlos hoy: el único pool con mineros es DGB con **1**
conexión y el beneficiario es el operador. Si se busca abrir el pool a terceros, PPLNS
primero (sin oráculo de precio) y solo después de PR-01 (madurez/reconciliación), que
es prerrequisito de ambos. FPPS recién con volumen y capital de reserva.

**Verificación de la decisión.** API `/api/users`: hoy 1 usuario en DGB y 0 en el
resto. Revisar trimestralmente.

---

## 13. Experimentos locales

Todo en `/tmp/opencode/pool-expert`, sin DB de producción ni sudo.

### 13.1 Convergencia de vardiff vs rate limit

Harness `vardiff_sim.c` compilado contra el `src/vardiff.c` real; minero Poisson de
hashrate fijo, `targetTime=10`, `retargetTime=60`, `minDiff=0.0001`,
`maxDiff=1e6`.

| Hashrate | diff inicial | diff ideal | Shares en el 1er segundo | Tiempo a ±20 % | Retargets |
|---|---|---|---|---|---|
| 10 TH/s | 0.001 | 23.283 | **2.327.837** | 1.880 s (31 min) | 105 |
| 52 TH/s | 5.000 | 121.072 | 1 | 311 s | 105 |
| 1 PH/s | 65.536 | 2.328.310 | 2 | **nunca** (tope 1e6) | 11 |

Lectura: con 100 msg/s de rate limit, el caso 1 muere en el primer segundo; con
`maxDiff` 1e6 el caso 3 nunca llega al target. Ambos son configurables
(`src/config.c:1128-1142`, `1165-1168`), pero los defaults no protegen al ASIC.

### 13.2 Binario real con template estático

`build/spiral-pool -config static.yaml` (puertos remapeados a 13333/18090, sin nodo ni
DB). Resultado: `/health` = `{"status":"ok","version":"V2","poolsOnline":1}` aun sin
nodo; `/api/pools/xec_test/network` = `{"coin":"XEC","difficulty":...,"height":0,
"hashrate":0.0}`; `/api/stats` reporta `node.subversion: "spiral-pool-c/0.1.0"` y
`synced: true` sin nodo. Confirma §8.1 y §6.4: "ok" y "synced" son constantes, no
chequeos.

### 13.3 Cálculo: anillo de 8192 muestras

No es una corrida sino la fórmula con los valores del código: cobertura =
8192 / shares/s. A 100 shares/s: 82 s de las 900 s de `d15`. A 3.550 shares/s (1 EH/s
a diff 65.536): 2,3 s. El divisor sigue siendo 900 (`src/api.c:218-224`).

---

## 14. Lo que NO recomiendo (y por qué)

- **PPLNS/FPPS ahora** (§12): sin madurez ni reconciliación, y con un solo minero.
- **HA activa/activa del pool**: el estado del job y el `submitblock` exigen un único
  dueño del bloque; un standby frío con systemd watchdog cubre el caso real.
- **Meter TLS/SV2 en el loop epoll ahora**: no hay medición de que sea el cuello de
  botella (`docs/EHS-DESIGN.md:182-192`) y agranda el blast radius de un rediseño ya
  validado.
- **Bajar el rate limit por defecto para "proteger" el CPU**: el rate limit no es la
  protección correcta; el vardiff sí (QW-03).
- **Confiar en `/health` actual para monitoreo**: es una constante (§8.1).

---

## 15. Anexo: compatibilidad MiningBoard / miningpoolstats

El contrato del panel Go ya está cubierto (`/api/pools`, `/api/stats`, `/api/users`,
`/api/blocks`, `/api/pool`, `docs/DESIGN.md:151-160`). Para boards externos falta:

1. **Estabilidad y documentación del contrato**: no hay `docs/API.md` con shapes y
   versionado; los consumidores dependen de campos no documentados.
2. **Acceso sin token para lecturas públicas** o un prefijo público explícito (§9.2).
3. **Campos que un board consume y hoy faltan o son falsos**: hashrate real (§6.1),
   `networkHashrate` (§6.4), `blocksFound`, `confirmations`/`reward` por bloque
   (PR-01), ventanas largas (§6.3), `workers` autorizados.
4. **Endpoint por pool estilo miningpoolstats** (propuesta, no especificación
   existente): `GET /api/pools/<id>/public` →
   `{"pool":"0c0d3-dgb","coin":"DGB","algorithm":"sha256d","pool_hashrate":…,
   "network_hashrate":…,"miners":…,"workers":…,"blocks":…,"last_block_height":…,
   "last_block_time":…,"share_rate":…}`. Se puede armar con lo que ya hay en
   `panel_pool_json` (`src/api.c:324-475`) más los campos de §6.4.
5. **CORS**: configurable (`api_cors_origin`, `src/api.c:203-207`), documentar que
   debe vaciarse si no se quiere exponer.

Verificación: un script `tests/public_api_contract_test.py` que valide keys, tipos y
que ningún campo "vivo" sea 0 por construcción.

---

## 16. Estado de aplicación (2026-12-17)

Este documento se conserva tal como lo entregó el experto. La siguiente tabla
marca cada ítem después de la implementación en `spiral-pool-c` (commit local
`Fixed-Pool-C`, sin push). El detalle de los cambios está en `RESULT.md`
§"Aplicación de la revisión experta".

### 16.1 Quick wins

| ID | Estado | Qué se hizo / motivo | Test de regresión |
|---|---|---|---|
| QW-01 | **APLICADO** | Historia de 4 templates en el job manager: un bloque encontrado sobre un job reemplazado se arma con el template con el que se validó la share. Además el bloque se encola y persiste (PR-01). | `unit.c::test_job_history`, `rpc_mock_test.py` (spool + reintento) |
| QW-02 | **APLICADO** | `varDiff.enabled` default 1; un `enabled: false` explícito gana; `initial` se limita a `maxDiff`; documentado en `config.example.yaml`. | `unit.c::test_config`, `client_test.py::vardiff_phase` |
| QW-03 | **APLICADO** | Durante 120 s, exceder el rate limit sube la dificultad x64 (1/s) y descarta el mensaje en vez de cerrar; retarget temprano por conteo y ramp x16. | `unit.c::test_vardiff_ramp`, `client_test.py::rate_limit_phase` |
| QW-04 | **APLICADO** | Hashrate y shares/s desde las ventanas `d1/d5/d15` (suma de dificultades), no desde vida media x diff inicial; misma función para la API y `poolstats`. | `unit.c::test_hashrate_window` |
| QW-05 | **APLICADO** | `/health` es readiness real (503 con `rpc_down`/`no_job`/`job_stale`/`db_down`), `/live` siempre 200 y `/ready` alias. No hace RPC, así que responde con nodo colgado. | `api_test.py`, `api_slow_node_test.py` |
| QW-06 | **APLICADO** | Unit con `User=spiralpool`, `ProtectSystem=strict`, capabilities vacías, `WatchdogSec=30` y `sd_notify` en el binario. | `unit_file_test.py`, `notify_test.py` |
| QW-07 | **APLICADO** | `networkHashrate` en `/api/pools/<id>/stats` y `hashrate` en `/network` desde `getmininginfo`. | `rpc_mock_test.py` |
| QW-08 | **APLICADO** | `blocksFound` desde `COUNT(*)` de `blocks_<pool>` en `/api/pools/<id>/stats` (el panel ya lo hacía). | `db_test.sh` (total de filas) + `api_contract_test.py` (shape) |
| QW-09 | **APLICADO** | El ban solo cuenta códigos 20/22; low-diff (23) y stale/job-not-found (21) no incrementan. | `unit.c::test_share_validation` |
| QW-10 | **APLICADO** | Cada `mining.set_difficulty` va seguido de `mining.notify` con `clean=false`; en SV2 `SetTarget` ya va seguido de `NewMiningJob`. | `client_test.py::submit_shares` |
| QW-11 | **APLICADO** | Shares aceptadas a DEBUG en V1 y SV2; INFO queda para bloques, retargets y errores. | `client_test.py` (corre en debug) |
| QW-12 | **APLICADO** | Cache de clasificación por hash (TTL 60 s) y máximo 5 RPC/s por pool; el API ya no hace un RPC por fila y por request. | `api_slow_node_test.py`, `api_contract_test.py` (camino DB con datos no cubierto: ver 16.4) |
| QW-13 | **APLICADO** | `config.example.yaml` documenta `api_token`, `port_tls`/`tls`, `varDiff`, `rateLimit`, `ioThreads`, `maxConnectionsPerIP`, `fee_address`/`fee_percent` y `blockSpoolDir`. | `unit_file_test.py` |
| QW-14 | **APLICADO** | `units/spiral-pool-c.logrotate`: daily, rotate 14, compress, copytruncate. | `unit_file_test.py` |
| QW-15 | **APLICADO** | `connectedpeers` real en `poolstats` (parámetro nuevo en `sp_db_record_poolstats`, tomado de `getnetworkinfo`). | `db_test.sh` (`connectedpeers = 3`) |
| QW-16 | **APLICADO** | `ntime` se rechaza si es menor que `job.ntime`; ventana `[job.ntime, job.ntime+7200]` (coincide con DESIGN.md). | `unit.c::test_share_validation` |

### 16.2 Proyectos

| ID | Estado | Qué se hizo / motivo | Test de regresión |
|---|---|---|---|
| PR-01 | **APLICADO** | Pipeline confiable: armado desde historia de jobs, spool en disco, hilo de envío con backoff 5 s..5 min, fila `pending` con reward, reconciliación `confirmed`/`orphaned` cada 5 min, confirmaciones en la API. Madurez se muestra como confirmaciones (no hay columna nueva en el schema compartido con Go). | `unit.c::test_job_history`, `rpc_mock_test.py`, `db_test.c` (update de estado) |
| PR-02 | **APLICADO** | `/metrics` Prometheus, watchdog de antigüedad del job, `rpc_ok` tras 3 fallos, `sd_notify`/`WatchdogSec`, reglas de alerta de ejemplo en `units/spiral-pool-c-alerts.yml`. | `api_test.py` (formato), `notify_test.py`, `api_slow_node_test.py` |
| PR-03 | **PARCIAL** | Núcleo aplicado: retarget por conteo, ramp x16/x4, clamp, gracia multi-retarget. No se expusieron métricas por sesión ni se guardó una fila por retarget (requiere schema compartido y no era crítico para no perder dinero). | `unit.c::test_vardiff*`, `client_test.py::vardiff_phase` |
| PR-04 | **APLICADO** | Orden `(priority asc, weight desc)`, estado por nodo, failover por error de transporte con reintento, retorno al primario y ZMQ de todos los nodos; métricas `sp_node_up`/`sp_node_active`/`sp_node_switches_total`. | `failover_test.py` |
| PR-05 | **APLICADO** | Ventanas exactas por buckets de 1 s (el anillo de 8192 ya no trunca `d15`); el anillo queda para best/last por worker. Las ventanas 1h/6h/1d/7d siguen derivadas de 15m (fuera del alcance de este ítem). | `unit.c::test_hashrate_window` (buckets) |
| PR-06 | **DESCARTADO** | Retención/particionado/backup de la DB: requiere acceso y política sobre la DB de producción; no se toca desde este repo. RPO/RTO siguen documentados en `docs/DESIGN.md`. | — |
| PR-07 | **DESCARTADO** | Interop SV2 real: hace falta firmware/hardware que confíe en la authority key; no hay SV2 real disponible. Los tests C↔C existentes siguen verdes. | — |
| PR-08 | **PARCIAL** | `submitblock` ya no corre en el loop de shares (hilo dedicado de PR-01). El sharding del set de duplicados se descarta: no hay medición que lo justifique y toca una estructura caliente. | `rpc_mock_test.py` (submit asíncrono) |
| PR-09 | **DESCARTADO** | PPLNS/FPPS: el experto recomienda esperar; no hay ledger, madurez ni pagos, y hay un solo minero. Prerrequisito sería PR-01 (hecho) más el motor de pagos. | — |
| PR-10 | **DESCARTADO** | Consolidar 4 procesos en 1: no se justifica para un operador único; aumenta el blast radius. Un standby frío con el mismo YAML cubre la disponibilidad. | — |

### 16.3 Aplicado fuera de la lista original

- Rate limit de SV2 configurable (`stratum.connection.rateLimit`, mínimo 50
  por el framing binario) con la misma gracia de arranque que V1.
- `sd_notify` sin libsystemd y `WatchdogSec=30` en el unit.
- ZMQ suscripto a todos los nodos configurados, no solo al primario.
- `units/spiral-pool-c-alerts.yml` con reglas de alerta de ejemplo.

### 16.4 Límites honestos

- QW-08 y QW-12 ejercitan el camino con DB solo a nivel primitivas
  (`db_test`); no hay un test HTTP con PostgreSQL efímero que verifique
  `blocksFound` o el cache de clasificación con filas reales.
- Las ventanas 1h/6h/1d/7d del panel siguen siendo copias de 15m (§6.3).
- `poolEffort` sigue en 0; `blockReward` se puebla desde la última fila de la
  DB.
