# 0c0d3 Pool C

**Arquitectura tomada de Spiral Pool (Go), reimplementada en C puro por
[0c0d3](https://github.com/0c0d3).** Misma arquitectura, mismo schema de
configuración YAML, mismo schema de base de datos y mismo wire Stratum; solo
cambia el lenguaje. Soporta V1, TLS y V2 (Noise NX) para DGB, BTC, BCH y XEC
(todas SHA256d).

Estado actual: Milestone 1 completo y verificable (ver [RESULT.md](RESULT.md)):
servidor Stratum V1 multi-puerto/multi-moneda, validación real de shares,
template desde nodo JSON-RPC, `submitblock`, API HTTP, DB PostgreSQL opcional,
TLS y harness de fuzz. No es todavía un port completo de Spiral.

## Build

Dependencias (Ubuntu/Debian): `gcc`, `make`, `libssl-dev`, `libyaml-dev`,
`libjson-c-dev`, `libpq-dev`, `libmicrohttpd-dev`, `libzmq3-dev`.

```bash
make            # release: -Wall -Wextra -Werror -O2 -flto + hardening fijo
make test       # unit + Stratum + mock RPC + multipuerto + TLS + API + DB
make test-asan  # las mismas pruebas con ASan/UBSan/LSan
make tsan       # stress de sesiones bajo ThreadSanitizer
make fuzz       # 100 000 iteraciones con ASan/UBSan
make bench      # benchmark de validación de share
make clean
```

Flags de hardening fijos: PIE, RELRO+now, `-fstack-protector-strong`,
`-fstack-clash-protection`, `-D_FORTIFY_SOURCE=3`.

## Ejecutar

```bash
# Config de prueba autocontenida (sin nodo ni DB), puerto 3333, API 8090:
./build/spiral-pool -config config/test-static.yaml

# Config real (ver config/config.example.yaml):
./build/spiral-pool -config config/config.yaml

# Solo validar configuración:
./build/spiral-pool --check-config config/config.example.yaml

# Fuzz manual:
./build/spiral-pool-asan --fuzz 200000 --seed 42
```

Con `config/test-static.yaml`, un minero Stratum V1 puede apuntar a
`127.0.0.1:3333` (worker cualquiera, password cualquiera) y el panel está en
`http://127.0.0.1:8090/`.

## API HTTP

- `GET /api/pools` y `/api/pools/<pool_id>` (`/stats`, `/network`,
  `/connections`, `/miners`, `/blocks`)
- `GET /health`
- Alias: `/api/stats`, `/api/users`, `/api/blocks`, `/api/pool`
- Dashboard estático desde `global.dashboard_dir`.
- `global.api_token` (opcional): exige `X-API-Key: <token>` o
  `Authorization: Bearer <token>` en `/api/*`; el dashboard lo toma de
  `localStorage.apiToken`.
- `global.api_cors_origin` (opcional): único origen CORS permitido; por
  default no se envía cabecera CORS.
- `api_bind_address` debe ser un literal IPv4 (error si no lo es).

La DB acepta `host` como path (`/var/run/postgresql`) para usar el socket Unix
de PostgreSQL. El bloque `database` del config de Spiral se acepta tal cual:
`sslMode` o `sslmode` (si están ambos gana `sslMode`), default `require` como
el Go, `sslRootCert`, `maxConnections` hasta 1000 y habilitación implícita si
hay `host`+`user` (el campo opcional `enabled: false` la deshabilita).

## Compatibilidad con la base de datos de producción

`tests/db_compat_test.sh` valida que las filas que escribe el C sean legibles y
consistentes para el schema de Spiral y las consultas del panel. No escribe en
las tablas de producción.

```bash
bash tests/db_compat_test.sh --local   # PostgreSQL efímero, sin root ni nodo
sudo bash tests/db_compat_test.sh       # DB y nodo DGB reales de producción
```

En producción crea una base aislada `spiral_c_compat_<stamp>`, la usa para el
pool C y la borra al final (salvo `--keep`). Si el rol del pool no tiene
`CREATEDB`, el script lo detecta y crea/borra la base como superusuario local:

```bash
runuser -u postgres -- psql -X -q -v ON_ERROR_STOP=1 -d postgres \
    -c 'CREATE DATABASE "spiral_c_compat_<stamp>" OWNER "<pool_user>"'
```

No cambia privilegios de producción. Detalle del análisis en
[docs/DB-COMPAT.md](docs/DB-COMPAT.md).

## Validación contra nodos reales

Requiere `sudo` porque el config de producción es root-only. Nunca toca el pool
de producción, sus servicios, tablas ni DB: solo lee el YAML.

```bash
sudo bash tests/real_node_all.sh    # DGB primero, luego BTC, BCH y XEC
sudo bash tests/real_node_test.sh DGB   # una sola moneda
```

Qué hace por moneda: extrae wallet/nodo/pool_id de
`/opt/spiralpool-test/config-prod.yaml`, genera un config temporal 0600 en
`/tmp` con UNA moneda (stratum 4333-4336, API 48091-48094, DB deshabilitada,
ZMQ apagado), arranca el binario C, y corre un cliente que hace subscribe,
authorize con la wallet real (`x;d=0.001`), recibe el `mining.notify` REAL
(generado con `getblocktemplate` del nodo), mina un nonce al target de prueba,
envía la share y verifica la aceptación comparando la altura del job contra
`getblockchaininfo`.

Qué esperar: una sección por moneda con
`RESULT coin=DGB status=PASS reason=share_accepted_height_verified` o
`status=FAIL reason=...` (nodo caído, wallet rechazada, RPC 401, etc.), y un
resumen sin credenciales en `/tmp/spiral-real-node-summary-*.txt`. La wallet y
las credenciales RPC nunca se imprimen.

Sin sudo se puede validar el harness contra el nodo simulado:

```bash
python3 tests/real_node_local_test.py ./build/spiral-pool
```

Nota de diagnóstico: en la corrida real BCH y XEC pasaron; DGB y BTC devolvían
HTTP 500 en `getblocktemplate`. El C mandaba `params: []`, pero el pool Go manda
por moneda `[{"rules":["segwit","digidollar-oracle"]},"sha256d"]` (DGB),
`[{"rules":["segwit"]}]` (BTC) y `[{"rules":[]}]` (BCH/XEC). Corregido en
`sp_gbt_params_for_symbol()` y en el cliente RPC, que ahora muestra el
`error.code/message` del daemon (redactado). Para confirmar:

```bash
sudo bash tests/real_node_all.sh
```

## Test en paralelo con el pool de producción (DGB)

Requiere `sudo` (lee el config root-only y escribe el log), pero **no toca** el
pool Go ni sus servicios/tablas: solo lee su YAML y verifica que los puertos de
producción (3335/6335/3445) sigan intactos antes/después.

```bash
sudo bash tests/dgb_parallel_test.sh    # arranca V1 4335, TLS 4345 y V2 6435 (+ API 48095)
sudo bash tests/dgb_parallel_stop.sh    # corta los tres listeners y limpia
```

El script imprime las instrucciones para el minero:

- `stratum+tcp://<IP-LAN>:4335` (Stratum V1)
- `stratum+ssl://<IP-LAN>:4345` (Stratum V1 sobre TLS)
- `stratum2+tcp://<IP-LAN>:6435/<authority-pubkey-hex>` (Stratum V2; el esquema
  publicado es `stratum2+tcp` y lleva la pubkey x-only de la autoridad en el path)
- usuario `<wallet real>.worker`, password `x;d=100000`

La pubkey de autoridad se deriva del `authority.key` que el pool crea en
`stratum_v2_key_dir` (`build/sv2_pubkey <keydir>/authority.key`); el script solo
imprime la mitad pública, nunca la privada. Si el binario no está compilado, la
URL muestra `<authority-pubkey-hex>` como placeholder.

**TLS:** `stratum+ssl://` usa el certificado configurado (por defecto
`/etc/ssl/spiral-stratum.crt`, normalmente **autofirmado**). Muchos mineros lo
rechazan al verificar el certificado. Para pruebas locales usá V1 (4335) o V2
(6435); TLS solo si el minero ignora la verificación. El TLS confiable es el de
producción (stunnel + Let's Encrypt).

DB deshabilitada y ZMQ apagado en la config temporal (0600). El log del pool C
queda en `/var/log/spiral-c-dgb.log` (600) y el script de stop lo borra por
default (`SP_DGB_KEEP_LOG=1` para conservarlo).

Validación local sin sudo, contra nodo simulado:

```bash
python3 tests/dgb_parallel_local_test.py ./build/spiral-pool ./build/sv2_client
```

## Cutover final de DGB (lo ejecuta el usuario)

```bash
sudo bash tests/final_prod_cutover.sh --coin DGB   # una moneda por vez (DGB|BTC|BCH|XEC)
sudo bash tests/final_prod_cutover.sh --coin BTC
```

Cada corrida hace backup, deshabilita SOLO esa moneda en el Go, arranca su
proceso C con su config/pid/log propios, verifica y imprime el rollback.
`tests/final_prod_dgb.sh` queda como wrapper de `--coin DGB`.

Detalle completo, rollback manual y dry-run sin sudo en
[docs/CUTOVER.md](docs/CUTOVER.md). El script restaura dueño/grupo/modo del
config Go (`root:<grupo del pool>` 640) tras cada edición/restauración, verifica
que el usuario del servicio pueda leerlo, y aborta temprano si los archivos TLS
no son legibles por el pool. Si `dgbstratum-ui.service` ocupa el 8092, el cutover
la detiene (y la restaura en el rollback); con éxito, el panel DGB lo sirve el C.
La salud de BTC/BCH/XEC se chequea contra las APIs
por moneda del panel (8091/8090/8096, `synced` + `block_height`) con fallback al
endpoint global solo si está habilitado. Para exponer el V2 del C por el VPS:

```bash
bash tests/v2_public_braiins.sh          # instrucciones + URL stratum2+tcp
bash tests/v2_public_braiins.sh --run    # túnel ssh -R en primer plano
```

## Estructura

```
src/        config, log, crypto, rpc, job, share, stratum, db, api, zmq, tls, main
tests/      unit.c, client_test.py, rpc_mock_test.py, multiport_test.py,
            tls_test.py, db_test.c/.sh
docs/       DESIGN.md (arquitectura, wire, límites, desviaciones)
config/     config.example.yaml, test-static.yaml
dashboard/  dashboard.html mínimo
evidence/   logs de build/test/fuzz y hashes de binarios
```

## Principios de seguridad

- Límite estricto de 16 KiB por línea, 32 branches, coinbase 4096 B, worker
  128 B; conexiones y rate limit acotados; baneo temporal de IP.
- Sin `strcpy`/`strcat`/`sprintf`/`gets`; `snprintf` y copias con longitud
  verificada.
- Todo input de red se valida; retornos de sockets, malloc, OpenSSL, libyaml,
  json-c y libpq chequeados.
- Fuzz obligatorio antes de conectar a producción.

Ver [docs/DESIGN.md](docs/DESIGN.md) para el detalle, [RESULT.md](RESULT.md)
para el estado honesto por módulo y desviaciones, y [FIXES.md](FIXES.md) para
la auditoría de seguridad ID por ID.

## License

The C implementation is licensed under **CC BY-NC 4.0** - Creative Commons
Attribution-NonCommercial 4.0 International
(https://creativecommons.org/licenses/by-nc/4.0/): non-commercial use with
attribution.

The **architecture is inspired by Spiral Pool** (the Go mining-pool engine),
which remains under its original BSD 3-Clause terms. See [LICENSE.md](LICENSE.md)
for the full text and third-party notices.
