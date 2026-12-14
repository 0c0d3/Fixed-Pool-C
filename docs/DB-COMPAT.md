# Compatibilidad de escritura C ↔ base de datos de Spiral

Este documento analiza el contrato entre las filas que escribe el port C
(`src/db.c`) y el schema/consultas que usan el pool Go de Spiral en producción y
el backend del panel (`/tmp/serve_coin_ui.py`). La prueba ejecutable vive en
`tests/db_compat_test.sh` (+ `tests/db_compat.py`).

## 1. Fuentes del contrato

| Fuente | Qué define |
|---|---|
| `Spiral-Pool-main/src/stratum/internal/database/migrate.go` | Tablas V1: `shares_<pool>`, `blocks_<pool>`, `miners`, `poolstats`, migraciones 1-11 |
| `.../database/migrate_v2.go` | Columnas V2 sobre las mismas tablas (`coin`, `submitted_node`, …) |
| `/tmp/serve_coin_ui.py` | Consultas exactas del panel (`SHARES_SQL`, `WORKERS_SQL`, `POOLSTATS_SQL`, `BLOCKS_SQL`) |
| `spiral-pool-c/src/db.c` | INSERTs que ejecuta el C |
| `/opt/spiralpool-test/config-prod.yaml` | Config real (root-only): credenciales, `pool_id`, `maxConnections`, `sslMode` |

El test no copia el DDL a mano sin control: `tests/db_compat.py verify-ddl`
parsea `migrate.go`/`migrate_v2.go` y falla si la definición embebida en el
harness deja de coincidir en columnas o tipos.

## 2. Contrato de escritura del C

`sp_db_record_share` (`src/db.c:234`), `sp_db_record_block` (`:313`),
`sp_db_upsert_miner` (`:382`) y `sp_db_record_poolstats` (`:409`).

| Tabla | Columnas que escribe el C | Columnas que deja al default |
|---|---|---|
| `shares_<pool>` | `poolid`, `blockheight`, `difficulty`, `actual_difficulty`, `networkdifficulty`, `miner`, `worker`, `useragent`, `ipaddress`, `source` (`stratum`), `coin`* | `created` (`NOW()`), `id` |
| `blocks_<pool>` | `poolid`, `blockheight`, `networkdifficulty`, `status`, `miner`, `reward`, `source` (`stratum`), `hash`, `coin`* | `id`, `created`, `type`, `confirmationprogress` (0), `effort`, `transactionconfirmationdata`, `submitted_node`, `submission_attempts`, `orphan_mismatch_count`, `stability_check_count`, `last_verified_tip` |
| `miners` | `poolid`, `address`, `lastactivity` (`ON CONFLICT (poolid,address) DO UPDATE`) | `id`, `created` |
| `poolstats` | `poolid`, `connectedminers`, `poolhashrate`, `sharespersecond`, `networkdifficulty`, `blockheight`, `connectedpeers` (0) | `id`, `created`, `networkhashrate`, `lastnetworkblocktime` |

`*` `coin` sólo se envía si el C detectó la columna V2. El sondeo es por estado
(`coin_column`/`block_coin_column` en `src/db.c`): si el primer INSERT devuelve
SQLSTATE `42703` (undefined_column) se reintenta sin `coin`.

Visibilidad de errores: el share se responde al minero (`result: true`) antes de
hacer el INSERT, así que un fallo de DB **no** se ve en el cliente. Cada error de
`PQexecParams` se loguea como warning en el log del pool
(`database record_share failed: ...`) y el pool sigue operando. El harness
conserva ese log (redactado) en `evidence/db-compat/` cuando la corrida falla.

Consecuencias que el schema debe cumplir:

1. `shares.actual_difficulty` **debe existir** (migración 11 del Go). No hay
   fallback para esta columna: si falta, todos los INSERT de shares fallan con
   warning (el pool sigue funcionando sin persistir).
2. `created` debe tener `DEFAULT NOW()` en shares, blocks y poolstats (el C no
   la envía).
3. `blocks.confirmationprogress` debe tener default 0 para que el panel muestre
   confirmaciones coherentes.
4. `miners` necesita `UNIQUE(poolid, address)` para el `ON CONFLICT` (el C hoy
   no llama a `sp_db_upsert_miner`, pero la función existe).
5. `coin` es opcional: el C funciona con schema V1 (sin columna) y V2.

## 3. Contrato de lectura del panel

`serve_coin_ui.py` consulta (extractos literales):

- `SHARES_SQL` sobre `shares_<pool>`: `SUM/MAX(difficulty)`, `COUNT(*)`,
  `MAX(actual_difficulty)`, `MAX(created)` filtrados por ventanas de 1/5/15 min.
- `WORKERS_SQL` sobre `shares_<pool>`: `GROUP BY miner, worker`, sumas de
  `difficulty`, `COUNT(*)`, `MAX(actual_difficulty)`, `MAX(created)` (30 min).
- `POOLSTATS_SQL` sobre `poolstats WHERE poolid = '<pool_id>'`: `AVG(poolhashrate)`,
  `MIN/MAX(created)`, y la última fila por `id` de `poolhashrate`,
  `networkdifficulty`, `connectedminers`, `sharespersecond`.
- `BLOCKS_SQL` sobre `blocks_<pool>`: `blockheight`, `hash`, `miner`, `created`,
  `status`, `confirmationprogress`, `reward` (ORDER BY height DESC LIMIT 200).

El test ejecuta estas mismas consultas (extraídas con `ast` del fuente real, no
copiadas) a través de `psql -X -q -A -t`, igual que el panel, y valida tipos,
claves, sumas, altura, worker y status.

## 4. Análisis estático

### 4.1 Schema esperado (estado final tras las migraciones Go)

| Columna | Tipo Go | Uso C/UI | Crítico |
|---|---|---|---|
| `shares.poolid` | `VARCHAR(64) NOT NULL` | C escribe | sí |
| `shares.blockheight` | `BIGINT NOT NULL` | C escribe | sí |
| `shares.difficulty` | `DOUBLE PRECISION NOT NULL` | C escribe / UI suma | sí |
| `shares.actual_difficulty` | `DOUBLE PRECISION NOT NULL DEFAULT 0` | C escribe / UI `best_share` | sí |
| `shares.networkdifficulty` | `DOUBLE PRECISION NOT NULL` | C escribe | sí |
| `shares.miner` / `worker` | `VARCHAR(256)` (`miner` NOT NULL) | C escribe / UI agrupa | sí |
| `shares.useragent` / `ipaddress` / `source` | `VARCHAR(256/64/64)` | C escribe | sí |
| `shares.coin` | `VARCHAR(10) NOT NULL DEFAULT '<SYM>'` | C escribe si existe | sí (si existe) |
| `shares.created` | `TIMESTAMP NOT NULL DEFAULT NOW()` | C omite / UI filtra | sí |
| `blocks.status` | `VARCHAR(32) NOT NULL DEFAULT 'pending'` | C escribe / UI | sí |
| `blocks.confirmationprogress` | `DOUBLE PRECISION DEFAULT 0` | UI lee | sí |
| `blocks.hash` | `VARCHAR(128)` | C escribe / UI | sí |
| `blocks.reward` | `DECIMAL(28,12)` | C escribe / UI | sí |
| `blocks.last_verified_tip` | `TEXT` en producción (o `VARCHAR(64)` según migración) | ninguno | no |
| `poolstats.connectedminers/poolhashrate/sharespersecond/networkdifficulty/blockheight/connectedpeers` | `INTEGER`/`DOUBLE PRECISION`/`BIGINT` | C escribe / UI lee | sí |
| `miners` | `UNIQUE(poolid,address)` | `ON CONFLICT` | sí |

El estado final incluye la columna `coin` de V2 y los índices
`idx_blocks_<pool>_unique_hash`, `idx_shares_<pool>_worker_time`, etc.

### 4.2 Diferencias de configuración C ↔ Go

| Tema | Go (Spiral) | C (port) | Efecto |
|---|---|---|---|
| Clave SSL | `sslMode` | acepta `sslMode` y `sslmode` (gana `sslMode` si están ambas) | Compatible con el config de producción. |
| Default SSL | `require` | `require` (antes `verify-full`) | Igual que Go; `disable` sigue funcionando para 127.0.0.1 sin SSL. |
| Habilitación | no existe `enabled` | `enabled` opcional; si falta, la DB se habilita con `host` + `user` | El config de Spiral se usa sin editarlo; `enabled: false` sigue deshabilitando. |
| Conexiones | `maxConnections` (ejemplo 1000) | rango válido 1-1000 | Ya no rechaza el valor de producción. El harness abre ≤64 para no estresar el servidor. |
| Certificado CA | `sslRootCert` | `sslRootCert`/`sslrootcert` → libpq | Soportado. |
| Batching/HA | `batching`, `ha` | ignoradas | El C no las usa. |
| Timeout | contexto de query | `statementTimeout` (extensión C) | Sólo del port. |
| Unix socket | fuerza `sslmode=disable` | pasa el path a libpq (SSL no aplica al socket) | Equivalente en la práctica. |

### 4.3 Semántica de los datos

- El C guarda el string completo del worker en **`miner` y `worker`** a la vez
  (`src/stratum.c:795-796`). El Go separa dirección de minero y nombre de
  worker. El panel arma `f"{miner}.{worker}"`: con filas del C el nombre se
  duplica (`wallet.rig.wallet.rig`) salvo que el worker sea `default`.
- `blocks.reward` se escribe siempre `0` desde el camino de share; el C no
  calcula la recompensa real.
- `poolstats.poolhashrate` recibe la mejor dificultad de share, no un hashrate
  (`src/main.c:214`). El panel lo promedia como hashrate.
- `blocks.status` sólo toma `pending` o `submitted`; el panel lo normaliza a
  minúsculas y clasifica cualquier otro valor como pendiente.
- `blocks.hash` es el hash del share en orden de display
  (`sp_hash_to_target` invierte el hash interno), por lo que es comparable con
  `getblockhash`.
- En modo `test_template` el job tiene altura 0, por lo que
  `shares.blockheight` y `blocks.blockheight` valen 0; con nodo real la altura
  es la del template.

### 4.4 Quirks del migrador Go detectados

- `migrate_v2.go` reutiliza el nombre de índice `idx_<pool>_coin` para shares y
  blocks; con `IF NOT EXISTS` el segundo nunca se crea en PostgreSQL.
- `last_verified_tip`: la migración 10 lo crea como `VARCHAR(64)` y el
  `ADD COLUMN IF NOT EXISTS ... TEXT` de V2 sólo aplica si la columna no
  existía. En la producción real se observó `TEXT`; una secuencia de
  migraciones nueva produce `VARCHAR(64)`. El C no escribe ni asume el tipo de
  esta columna: el chequeo de schema acepta ambos.
- En `src/db.c:372-374`, tras un INSERT de bloque exitoso sin `coin`, el C
  marca `block_coin_column = 1` aunque la columna no exista. No pierde datos:
  el siguiente bloque hace un INSERT fallido extra y vuelve a caer a 0. Se
  documenta, no se corrige, porque no rompe la compatibilidad de schema.

## 5. Ejecución

```sh
# Modo local: PostgreSQL efímero en /tmp, test_template, sin nodo ni root.
bash tests/db_compat_test.sh --local

# Sólo el chequeo estático DDL embebido vs migrate.go/migrate_v2.go
python3 tests/db_compat.py verify-ddl

# Modo producción: requiere sudo (config root-only) y el nodo DGB real.
sudo bash tests/db_compat_test.sh

# Variantes útiles
sudo bash tests/db_compat_test.sh --keep --variant v1   # schema V1 (sin coin)
sudo bash tests/db_compat_test.sh --no-poolstats        # sin esperar 60 s
```

Flujo producción:

1. `read-prod` copia host/puerto/usuario/password a un env 0600 (nunca a
   stdout) y resuelve `pool_id` igual que el panel.
2. `db-create` crea `spiral_c_compat_<stamp>` en el servidor de producción
   (nunca escribe en las tablas de producción).
3. `apply-ddl` aplica el DDL derivado de `migrate.go`/`migrate_v2.go`.
4. `schema-diff` valida la base de prueba y, en sólo lectura, el schema real de
   producción.
5. `real_node_config.py` genera el config del nodo DGB; `patch-config` cambia
   la sección `database` para apuntar a la base de prueba usando la forma de
   producción (`sslMode`, sin `enabled`).
6. Se arranca el binario C, se minan N shares y se corren las consultas del
   panel (`ui-check`) esperando la fila de `poolstats` (se escribe cada 60 s).
7. Trap de salida: se detiene el pool y se borra la base de prueba (salvo
   `--keep`, que la conserva y avisa su nombre).

En modo local la variante v2 usa `sslMode` + habilitación implícita (forma de
producción) y la v1 usa `sslmode` + `enabled: true` (compatibilidad hacia
atrás), de modo que ambas claves quedan cubiertas end-to-end.

### 5.1 Privilegios para la base de prueba

Todas las conexiones de la prueba (aplicar DDL, INSERTs del pool, consultas del
panel) usan el rol de DB del pool, para validar exactamente lo que usan el pool
y la UI. Sólo `CREATE DATABASE`/`DROP DATABASE` de la base aislada puede
requerir más privilegios: si el rol no tiene `CREATEDB`, el script detecta el
error exacto de PostgreSQL (`permission denied to create database`) y
reintenta como el superusuario local de PostgreSQL:

```sh
runuser -u postgres -- psql -X -q -v ON_ERROR_STOP=1 -d postgres \
    -c 'CREATE DATABASE "spiral_c_compat_<stamp>" OWNER "<pool_user>"'
# y el equivalente:
runuser -u postgres -- psql -X -q -v ON_ERROR_STOP=1 -d postgres \
    -c 'DROP DATABASE IF EXISTS "spiral_c_compat_<stamp>"'
```

No se cambian roles ni privilegios de producción. Si tampoco hay acceso a
postgres (sin sudo), se informa el error exacto y no queda la base de prueba
creada. La sesión de `runuser` no hereda las variables `PG*` del pool.

### 5.2 Corrida de producción del 2026-12-14 09:47 (incidente y fix)

La corrida dio `PASS=8 FAIL=2`. La causa raíz del contrato de UI vacío **no**
fue el C ni el timing: `patch-config` apuntó el pool a la base de datos de
producción (`SP_DB_NAME` del config real) en vez de a la base aislada. Las
filas del share aceptado y de `poolstats` se escribieron en producción, no en
`spiral_c_compat_<stamp>`; por eso las consultas del panel contra la base de
prueba devolvieron todo en cero/None. El schema y el arranque del C sí pasaron.

Fix aplicado:

- `patch-config --dbname <TEST_DB>`: la base destino es siempre la aislada.
- `check-config-db`: antes de arrancar el pool se parsea el config generado y se
  aborta si `database.database` no es exactamente la base de prueba.
- El cliente ahora reintenta shares rechazadas por job stale/duplicado/baja
  dificultad (21/22/23) releyendo el último `mining.notify` del pool, hasta
  `--attempts` por share, y reporta dificultad total y máxima.
- `ui-check` polea hasta `--rows-wait` (90 s) la aparición de las filas en
  `shares_<pool>` y hasta `--poolstats-wait` la fila de `poolstats`, y valida
  `d15` contra la suma real de dificultades aceptadas (no contra `N × d`).
- En caso de fallo, `pool.log` y la salida del cliente se publican redactados en
  `evidence/db-compat/`.

La segunda share fallaba con el cliente viejo porque el job de DGB cambia cada
~15 s; el cliente no releía el nuevo job y seguía minando el anterior.

Filas de producción del run: un share con `miner`/`worker` terminados en
`.dbcompat` y hasta una fila de `poolstats` con `poolhashrate` minúscula. Para
identificarlas (solo lectura):

```sql
SELECT id, created, miner, worker, blockheight, difficulty
FROM shares_dgb_mainnet
WHERE miner LIKE '%.dbcompat' AND created >= '2026-12-14 09:47:00'
ORDER BY id;
SELECT id, created, poolid, connectedminers, poolhashrate, sharespersecond
FROM poolstats
WHERE poolid = 'dgb_mainnet' AND created BETWEEN '2026-12-14 09:47:00' AND '2026-12-14 09:50:00'
ORDER BY id;
```

La fila de shares es inequívoca por el sufijo `.dbcompat`; la de poolstats se
compara con las filas normales del pool Go y se decide con el usuario. No se
ejecutó ningún DELETE.

Cada corrida deja un log redactado en `evidence/db-compat/`.

## 6. Lo que no se puede probar sin sudo

En este entorno el usuario no tiene sudo sin contraseña, por lo que no se pudo
leer `/opt/spiralpool-test/config-prod.yaml` ni conectar a la PostgreSQL de
producción. Queda pendiente para la corrida del usuario:

- comparación contra el schema real de producción y credenciales reales,
- creación/borrado de la base de prueba en el servidor de producción,
- minado contra el nodo DGB real con la DB habilitada.

Todo lo demás (DDL, fallback V1/V2, INSERTs del binario C, consultas del panel,
poolstats) se validó localmente contra PostgreSQL efímero.
