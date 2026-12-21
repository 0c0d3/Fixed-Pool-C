# RESULT - spiral-pool-c

Estado real del entregable, sin maquillaje. El criterio de este milestone es
un pool Stratum V1 en C que compile sin warnings, pase tests y fuzz, y valide
shares end-to-end; **no** es un port completo de Spiral Pool.

## Auditoría de seguridad posterior

La auditoría externa (`spiral-c-audit/REPORT.md`, 28 hallazgos + 8 INFO) está
resuelta ID por ID en [FIXES.md](FIXES.md): 27 FIXED, 1 WONTFIX justificado
(SPC-27) y los INFO accionables corregidos. TSan queda sin reports en el stress
de sesiones y se agregaron tests de regresión (API, version rolling, BIP34,
log injection, credenciales RPC al máximo, coinbase_text de 122 chars).

## Evidencia (en `evidence/`)

| Prueba | Resultado |
|---|---|
| `make` release (`-Wall -Wextra -Werror -O2 -flto`, PIE/RELRO/NOW, FORTIFY=3) | OK, sin warnings |
| `make test` (unit + Stratum V1/V2 + mock RPC + multipuerto + TLS + API + DGB paralelo + DB) | OK |
| `make fuzz` (100 000 iteraciones, ASan+UBSan, LeakSanitizer) | OK, 0 crashes, 0 leaks |
| Cliente de test obteniendo share aceptada | OK (nonce minado, `result: true`) |
| Rechazos: duplicada 22, baja dificultad 23, en2 inválido 20, job desconocido 21, JSON -32700, línea >16 KiB | OK |
| Flujo GBT → job → share → `submitblock` contra nodo simulado | OK (header/coinbase/tx verificados) |
| Multi-moneda/multi-puerto (XEC y DGB en dos puertos) | OK |
| Stratum+TLS con certificado autofirmado | OK (TLS 1.3) |
| DB libpq contra PostgreSQL efímero en /tmp | OK TCP + Unix socket |
| `tests/db_compat_test.sh --local` (DDL Go + binario C + queries del panel) | PASS 14/14 (variantes V2 y V1) |
| Stratum V2 C↔C (standard, extended, multi-moneda XEC/DGB) | OK, share aceptada |
| TSan stress V1 y SV2 (conexiones, broadcast, unlink, handshake) | 0 races |
| API: bind inválido, token, CORS, symlink | OK |
| Benchmark de validación | ~146 k shares/s, ~6.8 µs/share |

## Módulos

| Módulo | Estado | Límites / notas |
|---|---|---|
| `config.c` (libyaml) | Implementado | Subconjunto del schema YAML de Spiral; claves desconocidas se ignoran para aceptar el config completo; anchors/aliases no soportados; extensiones `test_template`, `coinbase_script_hex`, `extranonce2_size`, `tls_verify`. El bloque `database` de Spiral se acepta tal cual: `sslMode`/`sslmode` (gana `sslMode`), `sslRootCert`, default SSL `require`, habilitación implícita con `host`+`user` (sin `enabled`), `maxConnections` hasta 1000 |
| `log.c` | Implementado | Niveles debug/info/warn/error, texto o JSON, timestamp UTC a stderr (journald). Rotación de archivo delegada a journald/logrotate, no in-process |
| `crypto.c` | Implementado | SHA256d con EVP, hex estricto, target compacto, merkle, header 80B, comparación target, conversión prevhash. Decodificación de direcciones: base58check con versiones por moneda (DGB incluido), bech32/bech32m y cashaddr (BCH/XEC), con vectores unitarios |
| `rpc.c` | Implementado | JSON-RPC HTTP/HTTPS, Basic auth, timeouts, 3 reintentos de transporte. Multi-nodo con selección por `(priority asc, weight desc)`, failover por error de transporte y retorno al primario (ver §Aplicación de la revisión experta) |
| `job.c` | Implementado | GBT → coinb1/coinb2/merkle/version/nbits/ntime/prevhash; reemplazo por bloque nuevo; `submitblock` con bloque completo. Sin witness commitment (monedas segwit pueden rechazar el bloque); coinbase con scriptSig altura+tag+extranonce y salida desde script/address |
| `stratum.c` | Implementado | V1 multi-puerto y multi-moneda, json-c strict, límite 16 KiB, rate limit 100 msg/s, baneo de IP, subscribe/authorize/notify/submit/set_difficulty/configure/suggest, `d=` en password, version rolling, TLS. Stratum V2 servido en `port_v2` (Noise NX, canales standard/extended, submit; ver sección SV2). Vardiff v2 por sesión (conteo + EMA, ramp x16, límites min/max, `d=` manual tiene prioridad). Sin smart multi-port (una moneda por puerto) |
| `sv2_encoding.c`, `sv2_noise.c`, `sv2_session.c` | Implementado | Framing binario SV2, handshake Noise NX (`#ifdef HAVE_SECP256K1`), canales standard/extended, jobs, shares con el mismo validador. Interop real con mineros SV2: **NO probada** (ver sección SV2) |
| `share.c` | Implementado | Coinbase/merkle/header/SHA256d, target de share y de red, ntime en `[job.ntime, job.ntime+7200]` (nunca hacia atrás), deduplicación global del pool (ring de 4096 con extranonce1 en la clave) |
| `db.c` (libpq) | Implementado | Pool simple de hasta 1000 conexiones con `sslmode`/`sslrootcert`, INSERT parametrizados en `shares_<pool>`, `blocks_<pool>`, `miners`, `poolstats` (mismo schema Go; detecta columna `coin` V1/V2). Solo escritura; sin migraciones ni batch |
| `api.c` (libmicrohttpd) | Implementado | `/api/pools`, `/api/pools/<id>[/stats|/network|/connections|/miners|/blocks]`, `/health` (readiness real), `/live`, `/ready`, `/metrics` (Prometheus), alias `/api/stats|/api/users|/api/blocks|/api/pool`, dashboard estático. Faltan endpoints admin/sentinel/multiport/portal/coins del Go |
| `zmq.c` (libzmq) | Implementado, no probado en runtime | Suscriptor `hashblock` que dispara refresh del job. Compila y se enlaza; no hubo nodo/publicador ZMQ en el entorno |
| `tls.c` (OpenSSL) | Implementado | Listener Stratum+SSL, TLS 1.2/1.3, cert/key del config; probado con certificado autofirmado |
| `main.c` | Implementado | `-config`, `--check-config`, `--fuzz`, `--seed`, `--version`, señales, cierre ordenado |

## Desviaciones inevitables / documentadas

| Tema | Go (Spiral) | Este port C | Motivo |
|---|---|---|---|
| Librerías | encoding/json, pgx, net/http, go-zmq | json-c, libpq, libmicrohttpd, libzmq | Equivalentes en C |
| Config | structs completos | subconjunto interpretado; el resto se ignora | Alcance de la sesión |
| Extranonce1 | gestión de sesión del pool Go | 4 bytes, contador global | Wire-compatible |
| Target de share | big.Float | long double | Precisión suficiente para M1 |
| Vardiff | automático | implementado v2: retarget por conteo además de EMA, ramp x16/x4, límites min/max, rate-limit de arranque con subida forzada; manual `d=` desactiva el ajuste | Simplificado vs. el Go (sin métricas por sesión ni historial de retargets) |
| Multi-puerto | smart port (una moneda por conexión) | un puerto por moneda | Pendiente |
| Failover de nodos | múltiples nodos con prioridad | orden `(priority asc, weight desc)`, failover por error de transporte, retorno al primario y ZMQ de todos los nodos | Básico: sin balanceo por peso efectivo |
| Stratum V2 | soportado | implementado: Noise NX, canales standard/extended, submit (probado C↔C, TSan/fuzz OK); interop real con mineros SV2 NO probada | Pendiente group channels, Reconnect y Job Declaration/Template Distribution |
| Deduplicación | global | por sesión (64) | Simplificación |
| API | suite V2 completa | subconjunto con los mismos campos | Parcial |
| DB | escritura+lectura+WAL+batching | escritura parametrizada | Parcial |

## No logrado en este entregable

- Smart multi-port routing.
- Witness commitment para monedas segwit (los bloques de monedas segwit pueden rechazarse; las shares sí se validan).
- Interop real de Stratum V2 con mineros SV2/hardware (probado C↔C).
- Paridad completa de endpoints API y lecturas desde DB.
- Prueba contra un nodo XEC real y contra la DB de producción (no disponibles
  en el entorno; la DB se probó en un cluster efímero).
- Prueba en vivo de ZMQ.

## Siguiente milestone

1. Smart multi-port.
2. ZMQ en vivo y balanceo multi-nodo por peso.
3. Paridad de endpoints API y lectura desde PostgreSQL.
4. Group channels SV2 y TLS con rotación de certificados.
5. Witness commitment y paridad con las monedas restantes de Spiral.

## Tweaks de latencia (fase 2 de la auditoría)

Medido con `make bench` (mismo binario release, LTO): **~148 000 shares/s,
~6.7 µs por share validado**; SHA256d de 80 B: ~480 000 hashes/s (~2.1 µs).
Un share hace 3 SHA256d (coinbase, merkle, header), así que el costo medido es
consistente con el trabajo criptográfico y no hay overhead absurdo. No quedó un
binario previo a la auditoría para medir el "antes": el número es el estado
final, comparado contra el costo criptográfico teórico.

| Tweak | Estado | Nota |
|---|---|---|
| TCP_NODELAY + SO_KEEPALIVE | Hecho | En cada conexión aceptada. |
| writev/batch de notificaciones | Hecho (parcial) | `sendmsg` con iovec para el JSON + `\n` en sockets planos; TLS sigue con dos `SSL_write` bajo el lock de escritura. |
| Sin malloc por share | Ya cumplido | La validación usa buffers de stack acotados; el snapshot del job es una copia fija (~9 KB). |
| Insert de DB batch/asíncrono | No hecho | Cambia la semántica de durabilidad/orden; el INSERT sigue siendo síncrono en el hilo de sesión con pool de conexiones y timeout. Documentado como pendiente. |
| epoll edge-triggered | Hecho (Track AE) | Loop epoll ET para Stratum V1 TCP plano (TLS/SV2 siguen con hilo por conexión); ver [docs/EHS-DESIGN.md](docs/EHS-DESIGN.md). |
| Midstate SHA256d precomputado | Hecho (Track AE) | Cache por sesión con clave (version, merkle root) + cache del merkle root por (job, en2): 1.65 µs/share vs 7.0. |
| `-flto` | Hecho | `-flto=auto` en release; sin warnings. |
| Socket Unix de PostgreSQL | Hecho | `database.host` con path se pasa nativo a libpq; probado en `tests/db_test.sh` (TCP + Unix socket). |
| Flags documentados | Hecho | Ver `evidence/hardening.txt` (PIE, RELRO, BIND_NOW, NX stack). |

## Harness de validación contra nodos reales

Agregado `tests/real_node_test.sh` / `real_node_all.sh` (+ `real_node_config.py`
y `real_node_client.py`) para que el usuario los corra con sudo contra los
nodos reales. Lee el config de producción solo-lectura, genera un config
temporal 0600 por moneda (DB deshabilitada, ZMQ apagado, puertos de prueba),
mina una share con `d=0.001` y valida altura contra `getblockchaininfo`.

- Probado localmente contra un nodo JSON-RPC simulado para DGB, BTC, BCH y XEC
  (`evidence/real-node-harness/local-all.log`): 4 PASS, sin fuga de wallet ni
  credenciales.
- NO probado acá contra nodos reales ni contra el config de producción
  (root-only, sudo): esa corrida la hace el usuario con
  `sudo bash tests/real_node_all.sh`.
- Se agregó decodificación cashaddr (BCH/XEC) y versiones base58 por moneda
  (DGB) en `job.c`, con vectores unitarios: sin eso BCH/XEC no podían arrancar.

## Corrida real de nodos y diagnóstico DGB/BTC

Corrida del usuario con sudo: BCH PASS, XEC PASS; DGB y BTC fallaban con
`getblocktemplate` HTTP 500 en loop y el cliente terminaba en timeout 124.

Causa raíz (según el pool Go, no adivinada): el C mandaba `getblocktemplate`
sin parámetros. El Go manda por moneda:
`[{"rules":["segwit","digidollar-oracle"]},"sha256d"]` para DGB (multi-algo),
`[{"rules":["segwit"]}]` para BTC y `[{"rules":[]}]` para BCH/XEC. DGB y BTC
rechazan la petición sin `rules`/algoritmo; BCH y XEC la aceptan.

Fixes:
- `sp_gbt_params_for_symbol()` en `job.c` replica los parámetros del Go.
- `rpc.c` ahora muestra el `error.code/message` del cuerpo JSON-RPC incluso en
  HTTP 500 (antes solo "HTTP status 500"), con user/password redactados.

Verificado localmente contra un daemon simulado (`tests/rpc_error_test.py`):
el mensaje del daemon aparece redactado y DGB/BTC envían los params correctos.
La confirmación contra los nodos reales requiere que el usuario re-corra
`sudo bash tests/real_node_all.sh` (no hay sudo en esta sesión).

## Compatibilidad con el config de base de datos de Spiral

Ajustes para poder apuntar el binario C al `config-prod.yaml` de Spiral sin editarlo (detalle en [docs/DB-COMPAT.md](docs/DB-COMPAT.md)):

- `sslMode` (Go) y `sslmode` (C histórico) se aceptan; si están ambos gana `sslMode`. Default `require` como Go (antes `verify-full`); `disable` sigue funcionando para PostgreSQL local sin SSL.
- `database.enabled` ya no es obligatorio: sin ese campo la DB se habilita si hay `host` y `user`; `enabled: false` sigue deshabilitando.
- `maxConnections` acepta 1-1000 (antes 1-64).
- `sslRootCert`/`sslrootcert` se pasan a libpq.
- `batching` y `ha` se ignoran (el C no las implementa).

Cubierto en `tests/unit.c` (claves, precedencia, default, auto-enable, tope 1000) y en `tests/db_compat_test.sh --local` (variante v2 con `sslMode` implícito y v1 con `sslmode` + `enabled: true` contra PostgreSQL efímero).

Para crear/borrar la base aislada de la prueba, si el rol del pool no tiene `CREATEDB` el harness detecta el error y reintenta como superusuario local de PostgreSQL (`runuser -u postgres -- psql ... CREATE DATABASE ... OWNER <pool_user>`), sin cambiar roles ni privilegios. Si no hay acceso a postgres (sin sudo) informa el error exacto y no deja basura.

Nota de schema: en producción `blocks.last_verified_tip` es `TEXT` (observado); una secuencia de migraciones nueva daría `VARCHAR(64)`. El C no escribe ni asume esa columna y el chequeo acepta ambos tipos.

Corrida de producción del 2026-12-14: `PASS=8 FAIL=2`. El contrato de UI falló porque `patch-config` apuntó el pool C a la base de producción en vez de a la aislada; las filas del share aceptado y de `poolstats` fueron a producción. Fix: `patch-config --dbname` y guard `check-config-db` antes de arrancar el pool. Además el cliente ahora reintenta shares stale/duplicadas releyendo el job (DGB cambia de bloque cada ~15 s) y el `ui-check` polea filas/poolstats hasta 90 s y valida contra la suma real de dificultades. En fallo, `pool.log` y la salida del cliente quedan redactados en `evidence/db-compat/`. Detalle e identificación de las filas en `docs/DB-COMPAT.md` §5.2.

## Stratum V2 (SV2)

Implementado siguiendo la arquitectura del Go (`internal/stratum/v2`), con
`#ifdef HAVE_SECP256K1` para el handshake. En este entorno libsecp256k1 0.2.0
está instalado (con schnorrsig), así que el handshake Noise NX completo se
compiló y se probó; la variante sin la librería también compila (stub).

| Pieza | Estado | Límites |
|---|---|---|
| Framing binario (header 6B, U24, 1 MiB) | Implementado | Fuzz 100k con ASan/UBSan |
| Encoders/decoders de mensajes | Implementado | Round-trip unitario + decoders endurecidos |
| Noise NX (ChaChaPoly+SHA256) | Implementado | Dos mensajes como el Go (sin acto 3) |
| ElligatorSwift | Implementado | OpenSSL BIGNUM; vectores BIP324 decode/ECDH OK |
| Certificado SIGNATURE_NOISE_MESSAGE + BIP340 | Implementado | Verificación opcional en el cliente de test |
| Canales standard y extended | Implementado | 10 canales/sesión, 32 jobs/canal |
| Jobs NewMiningJob/NewExtendedMiningJob/SetNewPrevHash | Implementado | El job SV2 referencia el job actual; jobs viejos = stale |
| SubmitShares Standard/Extended + Success/Error | Implementado | Mismo validador y accounting que V1 |
| SetTarget / SetCustomTarget / UpdateChannel / CloseChannel | Implementado | |
| Integración en `main`/pool (puerto `port_v2` por moneda) | Implementado | Multi-moneda probado con XEC y DGB |
| Group channels, Reconnect, Job Declaration / Template Distribution | No implementado | Pendiente |
| Interop real con mineros SV2/hardware | NO probado | Requiere hardware; el cliente de prueba es propio (C) |

Verificación: `tests/sv2_test.py` (handshake C↔C, SetupConnection, canal
standard y extended, job, share aceptada, multi-moneda), `tests/unit.c`
(vectores de encoding, ElligatorSwift BIP324), `make fuzz` (decoders SV2) y
`make tsan` (servidor SV2 bajo ThreadSanitizer, sin reports).

Desviaciones inevitables: la aritmética de ElligatorSwift usa OpenSSL BIGNUM en
vez de `secp256k1.FieldVal` (mismos resultados, verificados con vectores
oficiales); el cliente de test no fija la authority key (pasa NULL, como la
opción de test del Go); los jobs históricos no se conservan más allá del job
actual del manager.

## Cierre: witness, panel, cutover y V2 público

| Prioridad | Estado | Detalle |
|---|---|---|
| P0 witness commitment | **HECHO** | `default_witness_commitment` se incluye como última salida del coinbase (solo DGB/BTC; BCH/XEC lo ignoran), y el bloque se serializa con witness (reserved value 32 ceros) al enviar. El txid/merkle siguen usando la serialización legacy. Tests: vector unitario del coinbase SegWit y bloque completo en el mock (última salida = commitment, reserved value cero, weight BIP141 = 4·base+36 < 4M). |
| P2 cutover por moneda | **HECHO, sin ejecutar** | `tests/final_prod_cutover.sh --coin DGB|BTC|BCH|XEC` generaliza el cutover con tabla por moneda (V1/V2/TLS/API, panel, URL pública, paths propios `/etc/spiral-pool-c/<coin>.yaml`, `.../<coin>.pid`, `/var/log/spiral-c-<coin>-prod.log`). `final_prod_dgb.sh` queda como wrapper de `--coin DGB`; detecta "ya cortado" sin romper y, al verificar las otras monedas, acepta que estén deshabilitadas en el Go si su pool C las sirve (pidfile vivo); el health check acepta la forma del API Go y la del C. Mantiene backup, permisos `root:<grupo>` 640 verificados, deshabilitar solo esa moneda, health de las otras, stop del panel, reintentos de puertos, config C 0600 con DB/nodo reales, verificación de altura/sitio público y rollback automático con restauración del panel. Dry-run de las 4 monedas en `tests/final_prod_local_test.py`; no ejecutado contra producción. |
| P1 paridad del panel | **PARCIAL** | El API del C agrega las ventanas del panel (`d1/d5/d15`, `n1/n5/n15`, `last_share`, `best_share`, `pool_diff`, `workers`) a `/api/pools/<id>/stats` y `/api/stats`, más `blocks` y `poolStats`. Las ventanas por worker individual no se exponen (el panel Python las saca de `shares_<pool>`); `/api/users` muestra sesiones vivas. Endpoints del dashboard fuera del API del C (nodos, sistema, DigiDollar) no se replican. |
| P3 V2 público Braiins | **PREPARADO** | `tests/v2_public_braiins.sh` imprime el túnel `ssh -N -R 0.0.0.0:7435:127.0.0.1:6435`, el `permitlisten` del VPS y la URL `stratum2+tcp://dgbsolo.duckdns.org:7435/<authority-pubkey>`. Limitación del firmware Braiins documentada (no configura la authority key del pool; no verificable sin hardware). |
| P4 vardiff simple | **HECHO** | `src/vardiff.c`: EMA de intervalos entre shares aceptadas, factor acotado 0.5-2.0, límites minDiff/maxDiff, warm-up por shares y por tiempo, retargetTime; `d=` manual (o SetCustomTarget en SV2) desactiva el ajuste. Aplicado a sesiones V1 y canales SV2 (`set_difficulty`/`SetTarget` solo al cambiar). Tests unitarios y de integración. |

## Vardiff

Actualizado 2026-12-17: vardiff v2 (retarget por conteo, ramp x16/x4 y
protección de arranque ante rate limit). El detalle y los tests están en
§Aplicación de la revisión experta, al final del documento.

Implementado en `src/vardiff.c` (función pura y testeable) y enganchado en las
sesiones V1 (`stratum.c`) y canales SV2 (`sv2_session.c`):

- Estima el intervalo entre shares aceptadas con una EMA (alpha 0.3).
- Ajusta `difficulty *= clamp(target/EMA, 0.5, 2.0)` y luego lo acota a
  `[minDiff, maxDiff]` del config.
- No ajusta antes de 4 shares ni antes de un período target de historia; como
  mucho una vez por `retargetTime`.
- Si la sesión tiene dificultad manual (`d=` en password, `suggest_difficulty`,
  o `SetCustomTarget` en SV2), **nunca** se cambia.
- Envía `mining.set_difficulty` (V1) o `SetTarget` + job nuevo (SV2) solo cuando
  el valor cambió, y actualiza la dificultad de validación bajo lock. No hay
  grace period para shares ya enviadas con la dificultad anterior (concepto
  inexistente en este port); se documenta como límite.
- Log: `vardiff session=<id> old=<d> new=<d> interval=<s>`.

## Interop SV2 real (Braiins) - diagnóstico

Síntoma reportado: el handshake Noise completa contra el pool C de producción y
el minero Braiins reconecta en loop sin abrir canal.

Instrumentación agregada en `sv2_session.c`: se loguea a Info cada mensaje
recibido (`sv2 recv type=0x.. len=.. ext=..`), cada mensaje enviado
(`sv2 send type=0x.. len=..`), los campos de SetupConnection (protocolo,
versiones, flags, vendor, device) y el motivo de cierre. Con eso, la próxima
corrida real identifica el último mensaje antes del corte.

Comparación con el Go (`server.go`/`encoding.go`): el manejo de SetupConnection
es idéntico (protocolo 0, versión 2, rechazo solo de REQUIRES_WORK_SELECTION,
Success con flags 0). La diferencia real encontrada está en el handshake: el Go
implementa una variante NX de DOS mensajes (acto 1 del minero, acto 2 del pool),
mientras que NX estándar (SRI/Braiins) tiene un tercer acto con la clave estática
del minero y `se`. Con un minero de 3 actos, el servidor viejo derivaba las
claves tras el acto 2 y el primer frame posterior no descifraba -> loop.

Fix: el servidor C ahora detecta el acto 3 (peek no bloqueante + descifrado de
prueba; si no autentica, esos bytes se guardan para el frame reader y se sigue
con el modo de 2 mensajes). El cliente de test puede enviar acto 3 con `--nx3`.
Ambos modos se probaron C↔C: standard/extended, act2 y act3, share aceptada
(`tests/sv2_interop_local_test.py`, evidencia `evidence/sv2-interop/local.log`).

Token de autoridad para la URL: `base58check(0x0100 || x-only pubkey)`, el
formato que espera SRI; `build/sv2_pubkey --token <authority.key>` lo imprime.

Durante la depuración con un cliente Go de referencia (paquete v2 copiado a
/tmp, sin tocar el proyecto Go) se encontraron DOS bugs reales del handshake C:
faltaba el `MixHash(prologue vacío)` inicial y `Split()` usaba un HKDF
encadenado en vez de los dos outputs de UNA sola llamada HKDF. Ambos
corregidos. El cliente Go ahora completa handshake, SetupConnection, canal y
share aceptada contra el servidor C (`evidence/sv2-interop/go-client.log`).
El acto 3 de NX se soporta con estático de 64 B (ElligatorSwift) y de 32 B
(x-only), auto-detectado.

NO verificado acá: no hay minero Braiins ni acceso al log de producción, así que
el mensaje exacto donde Braiins se cortaba no se pudo capturar. El pool C de
producción NO se reinició (lo hace el usuario); con el binario nuevo, el log
mostrará si Braiins abre canal (`sv2 recv type=0x10/0x13`) o el punto exacto de
corte.

## Contrato JSON del dashboard DGB

`/api/stats`, `/api/users`, `/api/blocks` y `/api/pool` ahora devuelven los
shapes y nombres de campo que consume `refresh()` de
`/opt/dgbstratum/www/dashboard.html`. `/api/pools` mantiene el formato propio
del C.

| Endpoint | Campos |
|---|---|
| `/api/stats` | objeto plano: `node{blocks,synced,networkhashps,difficulty,subversion,connections}`, `pool{...}`, `block_height`, `height`, `synced`, `hashrate1m/5m/15m/1hr/6hr/1d/7d`, `runtime`, `lastupdate`, `timestamp`, `accepted`, `rejected`, `bestshare`, `pooldiff`, `diff`, `lastshare`, `SPS1m/5m/15m`, `networkhashps`, `networkdiff`, `version`, `connections`, `workers`, `users`, `blocksfound`, `confirmed`, `orphaned`, `pending`, `lastblock`, `blocks[]`, `found_blocks[]` |
| `/api/users` | `pool{...}`, `workers[]` con `worker/workername/user/username`, `hashrate1m/5m/15m/1hr`, `shares`, `accepted`, `bestshare`, `lastshare`, `difficulty`; `blocks[]`, `found_blocks[]` |
| `/api/blocks` | array con `height`, `block_height`, `hash`, `worker`, `miner`, `time`, `timestamp`, `status`, `confirmation`, `confirmations`, `coinbase` |
| `/api/pool` | el objeto `pool` completo (runtime, lastupdate, block_height, hashrates, SPS, accepted, bestshare, pooldiff, version, connections, workers, blocksfound, confirmed, orphaned, pending, lastblock, blocks) |

Valores: las ventanas d1/d5/d15 del ring de shares alimentan `hashrate1m/5m/15m`
y `SPS1m/5m/15m`; las ventanas largas (1hr/6hr/1d/7d) reutilizan la estimación
de 15m porque no se guardan en memoria.

Datos reales del nodo (con cache de 7 s y fallback al valor previo o al job si
el RPC falla): `node.networkhashps` y `node.difficulty` de `getmininginfo`,
`node.subversion` y `node.connections` de `getnetworkinfo`, y `node.blocks`
(cuando responde) que también alimenta `block_height`/`height`. En el nivel raíz
se espejan `networkhashps`, `networkdiff`, `version` y `connections` porque el
HTML prioriza el objeto plano sobre `node`.

`runtime`/`uptime` es el tiempo real desde el arranque del proceso C. Las
ventanas por worker (`bestshare`, `shares`) se agregan del mismo ring de shares
(15 min) en `sp_pool_workers_get`. `blocks`, `blocksfound`, `confirmed`,
`orphaned`, `pending` y `lastblock` se leen de `blocks_<pool>` cuando la DB está
habilitada (con `COUNT(*) OVER ()` para el total) y caen al ring en memoria si
no hay DB o la consulta falla.
El contrato se valida en `tests/api_contract_test.py` (claves exactas extraídas
del HTML, con una share real aceptada para que `workers[]` y `blocks[]` no estén
vacíos).

## Cambios recientes (2026-12-14/15)

- **Stratum V2 en C**: Noise NX `Secp256k1+EllSwift` (vectores BIP324), framing binario,
  canales standard/extended, `SetTarget`/`SetCustomTarget`, `UpdateChannel`, `SetNewPrevHash`,
  submit con el mismo validador, extranonce por canal, vardiff por canal, accounting y DB.
  Interop real con mineros SV2/hardware: NO probada (requiere hardware).
- **Vardiff V1** (EMA de intervalos, factor acotado, min/max del config). La dificultad manual
  (`d=` en password, `suggest_difficulty`, `SetCustomTarget`) tiene precedencia y nunca se ajusta.
- **Witness commitment** para monedas segwit (DGB/BTC): salida del template como última del
  coinbase, bloque serializado SegWit con reserved value de 32 ceros.
- **Duplicados**: se ackean (`result: true`, sin doble crédito) como el pool Go, y se reenvía el job
  actual tras el ack. Ventana de gracia de 60 s al cambiar la dificultad (shares en vuelo).
- **Workers**: las shares SV2 alimentan el anillo de estadísticas; los workers desconectados
  recientes se listan con hashrate estimado.
- **Bloques**: reconciliación de pendientes/submitted contra `getblockhash` del nodo (si el hash no
  coincide se muestra `orphan`) y log `block found ... submitted=N` al encontrar un bloque.
- **submitblock**: `inconclusive`/`duplicate` de BIP22 ya no se tratan como fallo de envío; el
  bloque que pierde la carrera por la misma altura se registra `orphan` y se loguea `block orphaned`.
- **API**: contrato del panel (`/api/stats`, `/api/users`, `/api/blocks`, `/api/pool`) idéntico al
  backend Python; `/api/pools` es propio.
- Validado contra los 4 nodos reales (share aceptada y altura verificada) y contra la DB de
  producción en base aislada (`db_compat_test.sh`: PASS).

## Bloque DGB huérfano (2026-12-15 02:22:50 -03): causa raíz

**No fue un job de 743 bloques atrás ni un hash mal armado: fue un bloque válido que perdió la
carrera por la misma altura.** El job era el actual (`height=24738948`, job `0d6d`); el nodo ya
había aceptado otro bloque a esa altura 8 s antes, y `submitblock` respondió `inconclusive`
(BIP22: bloque válido que no quedó en la cadena activa). El código anterior trataba `inconclusive`
como fallo de envío y guardaba `pending`.

### Evidencia

| Hora (-03) | Fuente | Hecho |
|---|---|---|
| 02:22:08 | digibyted | tip=24738947 |
| 02:22:42 | digibyted | `UpdateTip` height=24738948 hash=`000...040184...` (otro minero) |
| 02:22:45 | digibyted | tip=24738949 |
| 02:22:50 | spiral-pool | share DGB aceptada `height=24738948 job=0d6d actual=1.065e9` (≥ target de red) |
| 02:22:50 | digibyted | `Saw new header hash=000000000000000408103288...` height=24738948 (el bloque del pool) |
| 02:22:50 | spiral-pool | `block submit failed ... submitblock rejected: inconclusive` |

- El hash de la fila coincide exactamente con el header que el nodo vio
  (`...0408103288...`): no hay error de armado ni de hash (descarta H4).
- La altura 24738948 es la del job `0d6d` y la del tip del nodo en ese momento; no es "la altura
  del nodo al registrar" (descarta H2).
- `is_block` fue correcto: `actual=1.065e9` supera el target de red (`share.c:160`). El bloque era
  válido; el nodo lo indexó como side chain.
- `submitblock` sí se intentó (`rpc_ok=1`, no test mode): la línea warn existe. Respondió
  `inconclusive`, no hubo error de transporte (descarta H3 en su forma "no se intentó").

### Por qué la ventana 23:20-23:26 no era la correcta

La columna `created` de `blocks_dgb_mainnet` es un `TIMESTAMP` sin zona (`db_compat.py`). El epoch
informado (1797301371) es el string naive interpretado como UTC; el epoch real del evento es
1797312171 (3 h más). Los 743 bloques de diferencia son exactamente esas 3 h a 15 s/bloque. En la
ventana 23:20-23:26 el job era `0x852..0x85a` con height 24738199..24738227 y ninguna share de esa
ventana era bloque (la mejor `actual` fue ~1.3e7, muy por debajo del target de red). Ninguna línea
de bloque aparece ahí simplemente porque el bloque ocurrió 3 h después.

### ¿Por qué se perdió la carrera?

El tip nuevo (24738948) llegó a las 02:22:42 y la share salió 8 s después. El pool sin ZMQ solo
refresca por polling: `main.c:204-207` llama a `sp_pool_refresh_job` cuando
`now - job.created >= job_rebroadcast_s` (default 30 s, `config.c:683`; el ejemplo usa 5 s para
DGB). Los ids de job observados en el journal cambian cada ~2 bloques (mediana), consistente con
30 s de polling, no con 5 s. Con el template anterior el minero seguía trabajando sobre el padre
24738947; encontró un hermano del bloque ganador. Es una carrera inherente a la minería, no un bug
de altura/prevhash: el job tenía el prevhash correcto del padre.

Recomendación operativa (no requiere código): habilitar ZMQ `hashblock` para DGB o bajar
`job_rebroadcast` a 1-5 s para achicar la ventana.

### Fix aplicado

`sp_job_submit_block` ahora distingue el resultado BIP22 (`job.c:948`, `job.h:71`):
`SP_SUBMIT_OK`, `SP_SUBMIT_INCONCLUSIVE` (bloque válido, no es la cadena activa) y
`SP_SUBMIT_DUPLICATE`; solo un rechazo real o un error RPC queda como `SP_SUBMIT_ERROR`. Los dos
call sites (`stratum.c:950`, `sv2_session.c:750`) registran `orphan` para `inconclusive` (antes
`pending`), `submitted` para OK/duplicate, y loguean `block orphaned` en vez de
`block submit failed`. La reconciliación de `api.c:219-250` sigue marcando `orphan` al leer, pero
ahora la DB no queda mintiendo.

También se reemplazó un `snprintf` de copia entre buffers del mismo tamaño en `stratum.c` que
disparaba `-Wformat-truncation` al compilar TSan a `-O1` (warning preexistente, ajeno a este
incidente).

Regresión: `tests/unit.c` (mapeo de resultados) y `tests/rpc_mock_test.py` (el primer
`submitblock` del mock responde `inconclusive` y el segundo `null`; se verifican las dos líneas de
log y los dos headers enviados). `make test`, `make test-asan`, `make tsan` y `make fuzz` pasan.

## Segunda pasada de auditoría profunda (2026-12-15)

Se revisó módulo por módulo `src/` (13 303 líneas) priorizando los caminos vivos de
producción. 12 bugs reales corregidos con regresión; el detalle
ID→estado→evidencia está en
[BUG-HUNT-REPORT.md](BUG-HUNT-REPORT.md#deep-audit-pass-2---production-paths-2026-12-15).

| Área | Bug corregido |
|---|---|
| Version rolling | El mask BIP320 se aplicaba con clear-then-set; ahora se hace OR sobre la versión base (los mineros solo OR-ean y el daemon fija bits dentro del mask, p.ej. DigiDollar `0x00800000`). |
| mining.configure | Ya no se anuncian como rolables los bits que el template ya tiene fijos. |
| Rebroadcast | Un template sin cambios ya no se refresca cada segundo ni se reenvía con `clean_jobs=true`. |
| Coinbase | Se incluyen las salidas obligatorias de XEC (MinerFund, StakingRewards, descontadas del reward) y el oracle commitment de DigiDollar (DGB); longitudes varint acotadas. |
| SV2 | Un act3 fragmentado ya no se confunde con "sin act3" (causa del loop de reconexión); las shares se validan contra la dificultad del job referenciado, no la actual del canal. |
| Sesión | La escritura tiene presupuesto: un peer que no lee no puede colgar el broadcast ni el shutdown. |
| Menores | Estado de bloque huérfano `orphaned` (como el Go), API sin doble construcción del array de bloques, 6º parámetro opcional de `mining.submit` tolerante, `coinbase_script_hex` de hasta 256 B soportado. |

Gates de la pasada: `make` OK sin warnings, `make test` OK, `make test-asan` OK,
`make tsan` sin reports, `make fuzz` 100 000 sin crashes, `make bench`
~148 806 shares/s (~6.72 µs/share). Cada regresión nueva se corrió también
contra el código previo (stash temporal) y falla ahí.

## Escritura asíncrona en batch a PostgreSQL (spiral-c-dbasync, 2026-12-15)

Motivación: cada share aceptada hacía un INSERT síncrono en el hilo de sesión
(después de mandar el ACK al minero, pero antes de leer el próximo mensaje).
Con tasa alta de shares eso arrastra la sesión y compite por el pool de
conexiones.

### Diseño

- `src/dbq.{h,c}`: cola acotada MPSC (mutex + condvar, ring de operaciones de
  tamaño fijo, ~1 KB por slot) con política de descarte explícita y drenado al
  parar. Sin dependencia de libpq para poder testearla sin base de datos.
- `src/db.c`: un hilo escritor por pool toma lotes (hasta `batchSize` ops o
  `batchMs` de ventana) y los persiste en UNA transacción:
  `BEGIN` → INSERT multi-fila de shares por pool → miner/poolstats en orden →
  `COMMIT`. Si el schema no tiene columna `coin` (V1), el lote se reintenta una
  vez sin ella después del `ROLLBACK`.
- `sp_db_record_share`/`sp_db_upsert_miner`/`sp_db_record_poolstats` encolan
  cuando `database.async` está activo; `sp_db_record_block` sigue 100 %
  síncrono.
- Config nueva (extensión C, defaults en paréntesis): `async` (true),
  `queueSize` (1024), `batchSize` (128), `batchMs` (20).
- `sp_db_flush()` drena bajo demanda y `sp_db_metrics_get()` expone encoladas,
  escritas, descartadas, fallidas, lotes, tamaño máximo de lote y latencias.
  El escritor loguea un resumen cada 60 s con actividad, cada lote a nivel
  debug, cada descarte (rate-limited a 1/s) y el resumen final al cerrar.

### Semántica de durabilidad (explícita)

- **Apagado limpio (SIGTERM/SIGINT)**: `main` deja de aceptar, destruye los
  pools y `sp_db_close()` drena la cola antes de cerrar las conexiones. El
  drenado usa un watchdog de 5 s **sin progreso** (no un deadline total): un
  backlog grande se drena igual mientras el escritor avance; una base colgada
  abandona lo que quede, contado en `failed` y logueado.
- **Crash abrupto (SIGKILL, OOM, corte de energía)**: se puede perder el último
  lote (hasta `batchSize` ops / `batchMs`), porque el `COMMIT` no ocurrió. Es
  aceptable y queda documentado: `shares_<pool>` y `poolstats` son historial y
  estadística, no liquidación de balances (en modo SOLO el coinbase paga
  directo al minero). Los **bloques encontrados no dependen de la cola**: se
  persisten síncronamente y se loguean al instante.
- **Cola llena**: no se bloquea la sesión. La operación se descarta, se
  incrementa `dropped` y se emite un warning rate-limited. Justificación:
  bloquear el hilo de sesión reintroduce exactamente la latencia que se quiere
  quitar y se propaga a todos los mineros si la base se degrada; la memoria
  queda acotada por `queueSize`. Nunca es silencioso.

### Medición (Postgres 16 efímero local, `tests/db_test.sh`, 1000 shares)

| Camino | Costo del hilo de sesión | Persistencia | Lotes |
|---|---|---|---|
| Síncrono (1 INSERT/share) | 2154.50 ms → 464 shares/s | incluida | 1000 |
| Async batch | 1.41 ms → ~709k shares/s de encolado | 79.56 ms → ~12.6k ops/s | 8 (máx 128) |

El drenado del shutdown con 50 shares pendientes tomó 5.74 ms. Bajo TSan los
números son del mismo orden (encolado 9.91 ms, drenado 79.42 ms) porque el
costo está dominado por el round-trip a Postgres, no por el hilo nuevo.

**Cuándo conviene**: con pocos mineros y una base local rápida el INSERT
síncrono alcanza (464 shares/s por hilo de sesión ya cubre a un puñado de
ASICs). La cola rinde con contención del pool de conexiones (p. ej. 20
conexiones, muchas sesiones y la API leyendo a la vez), picos sostenidos de
shares o base remota con latencia: el hilo de sesión pasa de ~2.2 ms a ~1.4 µs
por share y la persistencia se agrupa en ~12.6k ops/s por conexión de
escritor. Para dimensionar: el escritor ocupa una conexión a la vez, así que
`maxConnections` debería quedar en ≥ 3 (sesiones + escritor + API).

### Tests

- `tests/dbq_test.c`: FIFO/vaciado, descarte con cola llena, ventana de lote,
  drenado después de `stop`, y concurrencia 2 productores/1 consumidor.
- `tests/db_test.c` + `tests/db_test.sh` contra Postgres efímero: TCP y socket
  Unix, camino síncrono y async; N shares encoladas → todas en la DB (el run
  async reparte entre dos pools para ejercitar el agrupado por tabla); un tail
  de 50 shares sin flush explícito → lo drena `sp_db_close()` (el conteo final
  falla si el flush de shutdown se rompe); bench síncrono vs async.
- ASan/TSan: `dbq_test` y `db_test` bajo ambos sanitizers; el hilo escritor
  real corre bajo TSan contra el Postgres efímero.

Gates finales (2026-12-15): `make` sin warnings (`-Werror`), `make test` OK,
`make test-asan` OK, `make tsan` sin reports, `make fuzz` 100 000 crashes=0,
`make bench` 151 905 shares/s. Evidencia en `evidence/async-db-2026-12-15/`.

## Tercera pasada: auditoría fina final (2026-12-15)

Base `e8455e8` (cola async de DB), sobre las 4 pools reales. Objetivo: buscar
bugs que quedaran después de las pasadas anteriores, con un harness diferencial
contra el Go de referencia además de la revisión manual.

### Harness diferencial C vs Go

- `tests/diff_harness.c` genera templates aleatorios válidos (alturas en
  límites BIP34/target, 0..40 transacciones, witness sí/no, salidas XEC
  MinerFund/StakingRewards, oráculo DigiDollar, scripts de 1..256 B, versiones y
  máscaras, 400 casos por seed) y corre el código C real: `build_gbt_job` (hook
  `SP_TEST_BUILD`), `sp_share_validate`, merkle, coinbase legacy/witness,
  header y bloque completo.
- `tests/go_diff/` se superpone a una copia del módulo Go de referencia y llama
  a sus propias funciones (`buildCoinbase`, `buildMerkleBranches`,
  `formatPrevHash`, `computeMerkleRoot`, `buildBlockHeader`, `buildFullBlock`,
  `coinbaseWithWitnessNonce`), no a una reimplementación.
- `make diff` compara campo por campo. Resultado final: **2000 casos (5 seeds x
  400), 0 diferencias**. `make diff-asan`: 200 casos bajo ASan/UBSan/LSan, 0
  diferencias y 0 reports.
- Dos diferencias se documentaron como NO bugs y el harness las normaliza: el
  push opcode de los extranonces y del texto del coinbase (el C los pushea, el
  Go los appendea crudo; ambos son válidos) y el strip del bit DigiDollar
  `0x00800000` que hace el Go para DGB (el C lo conserva y usa OR, SP-11).

### Hallazgos

| ID | Sev | Estado | Hallazgo | Evidencia |
|---|---|---|---|---|
| SP-23 | BAJA (consenso en cadena nueva/regtest) | **FIXED** | El push BIP34 de altura usaba siempre data push (`01 01` para altura 1) en vez de `OP_1`/`OP_0`. Bitcoin Core espera `CScript() << nHeight`, así que la coinbase de alturas 1..16 se rechaza; el Go usa `OP_N`. | Antes: 28/200 casos diferían, todos con altura 0,1,2,15,16. Después: 2000 casos, 0 diferencias. Unit test actualizado. |
| SP-24 | BAJA | **FIXED** | `sp_build_coinbase` acepta NULL con longitud 0 pero hacía `memcpy(dst, NULL, 0)` (UB). Guardados los cuatro memcpy. | UBSan lo marcó en el property test; `make test-asan` verde. |
| SP-25 | BAJA | **FIXED** | Un config de exactamente 4 MiB se rechazaba (off-by-one en `yaml_load_file`). Ahora el límite se chequea contra el largo real leído. | `--check-config`: 4 MiB-1 OK, 4 MiB OK, 4 MiB+1 rechazado. |
| SP-26 | BAJA | **FIXED** | `strtoul` aceptaba signo/espacios: `"-1"` envolvía a `ULONG_MAX` y pasaba el rango en 32 bits (campos numéricos GBT y `version-rolling.mask`). Ahora se exigen dígitos hex. | Revisión; en 64 bits no cambia nada para input válido. |

### Property tests

`tests/prop_test.c` (nuevo, corre en `make test` y `make test-asan`): tamaños de
extranonce 0..32, profundidad de merkle 0..32, CScriptNum en todo el rango
0..0xffffffff, conversión witness de transacciones aleatorias de 10..4096 B y de
una coinbase de 100 salidas, hex de hasta 10000 B contra un buffer de 256,
layout del header de 80 B.

### Riesgos residuales

Se cerraron el config de exactamente 4 MiB y los `strtoul` de 32 bits. Quedan
declarados: refresh sin rebroadcast si solo cambian txs/coinbasevalue/ntime;
base58 solo mainnet y HRP de bech32/cashaddr sin validar contra la moneda;
act3 opcional espera hasta ~3 s; clasificación de bloques con 1 RPC por fila;
supuesto de un solo hilo de MHD; extranonce SV2 fijo 4+8; políticas V1 de ntime
y worker más estrictas que el Go; bloque descartado como stale si cambia el job
entre validación y submit; anillo de duplicados de 4096; broadcast acotado a
30 s por peer lento; defaults TLS/RPC sin cambios; `coinbase_text` > ~80 B
falla al armar el job (el config acepta 127).

Detalle completo en `BUG-HUNT-REPORT.md` (pasada 3).

### Gates

`make` sin warnings, `make test`, `make test-asan`, `make tsan`, `make fuzz`
100 000 (0 crashes), `make bench`, `make diff` (5 x 400, 0 diferencias),
`make diff-asan` (200, 0 reports) y `gcc -fanalyzer` sobre 13 módulos sin
warnings. Evidencia en `evidence/final-audit-2026-12-15/`.

## Track AE: shares de escala EH/s (epoll + validación cacheada, 2026-12-16)

Objetivo: sostener la validación de shares equivalente a **>= 1 EH/s** de poder
de hash (3 552.7 shares/s a diff 65536) y medir el costo del pool con CPU y
memoria acotadas. Diseño completo, matemática EH→shares/s y límites en
[docs/EHS-DESIGN.md](docs/EHS-DESIGN.md).

### Qué cambió

- **I/O V1 event-driven**: `src/eventloop.{c,h}` (epoll ET + eventfd) y en
  `stratum.c` un loop que acepta, lee, escribe y ejecuta el protocolo de todas
  sus sesiones sin un hilo por conexión. Salida bufferizada no bloqueante con
  tope explícito de 64 KiB por sesión (backpressure: peer que no lee se
  desconecta, contador atómico `slow_peer_drops`, warning rate-limited).
  `stratum.ioThreads` (default 1, 1-64) levanta varios loops con
  `SO_REUSEPORT`. TLS y SV2 siguen con hilo por conexión (justificado en el
  doc: state machine TLS por sesión y pocas conexiones SV2, sin medición que
  justifique moverlos).
- **Validación**: `sp_sha256d` usa SHA256 one-shot sin allocar `EVP_MD_CTX`;
  midstate SHA256 y merkle root cacheados por sesión (1.67 µs/share vs 7.05);
  `sp_difficulty_to_target` extrae la mantisa exacta del `long double` (74 ns
  vs 1 993 ns); set de duplicados con fingerprints de 64 bits e índice hash
  encadenado (60 ns vs 7 031 ns, mismo anillo de 4096 y misma semántica de
  ack sin doble crédito).
- **Contadores atómicos** en el pool y `stratum.connection.rateLimit`
  configurable (default 100 msg/s por sesión).

### Medición

Microbench (`make bench`): validación 142 k shares/s; con cache de sesión
598 k shares/s (1.67 µs/share); duplicado 60 ns; target 74 ns.

Carga real (`tests/loadgen.c` + `tests/load_test.py`, 20 s, loopback, sin DB):

| Corrida | shares/s | CPU pool | Hilos pool | RSS | p50 / p99 |
|---|---|---|---|---|---|
| Antes, 72 conns | 3 547 | 0.427 cores | 78 | 19.9 MB | 165 µs / 395 µs |
| **Después, 72 conns (1 EH/s eq.)** | **3 546** | **0.190 cores** | **6** | **15.4 MB** | 1.02 ms / 2.07 ms |
| Antes, 288 conns | 28 433 | 2.040 cores | 294 | 35.2 MB | 100 µs / 596 µs |
| Después, 288 conns | 28 717 | 0.838 cores | 6 | 18.2 MB | 1.69 ms / 3.99 ms |
| Antes, 576 conns | 48 445 | 3.551 cores | 582 | 55.9 MB | 348 µs / 38.1 ms |
| Después, 4 loops, 288 conns | 87 705 | 2.921 cores | 9 | 18.5 MB | 2.83 ms / 7.55 ms |

En la tasa objetivo: 2.25x menos CPU, 13x menos hilos (78 -> 6; los hilos son
fijos, no crecen con las conexiones) y 23% menos RSS. Saturación del loop
nuevo: ~35 200 shares/s con un loop (~9.9 EH/s eq.) y 87 700 shares/s con 4
loops (~24.7 EH/s eq.).

### Gates

`make` sin warnings, `make test`, `make test-asan`, `make tsan` (0 races),
`make fuzz` 100 000 (0 crashes) y la corrida de carga de 60 s documentada en
`evidence/ehs/`. Soak de 60 s a 3550 shares/s (1 EH/s eq., 72 conns): 212 982
shares aceptadas, 0 rechazadas, 0.215 cores, 6 hilos, 15.5 MB, p50 727 µs,
p99 1.77 ms. Soak de 60 s a 20 000 shares/s (5.6 EH/s eq.): 1 199 793 shares
aceptadas, 0 rechazadas, 0.642 cores, p99 776 µs. Reproducir con `make load`.

## Aplicación de la revisión experta (POOL-EXPERT-REVIEW, 2026-12-17)

Fuente: [docs/POOL-EXPERT-REVIEW.md](docs/POOL-EXPERT-REVIEW.md). Los 16
quick wins y los proyectos críticos (PR-01..PR-05) están implementados y
probados; PR-06..PR-10 quedaron descartados con motivo (tabla completa al
final del review). No se implementó PPLNS/FPPS: el experto recomienda esperar
y no hay ledger ni madurez.

### Cambios de fondo

- **Pipeline de bloques (QW-01, PR-01, PR-08 parcial).** El job manager
  conserva los últimos 4 templates, así que un bloque encontrado sobre un job
  recién reemplazado se arma contra el template con el que se validó la share
  (`sp_job_manager_template_for`). El bloque se escribe en un spool
  (`global.blockSpoolDir`, default `/var/lib/spiral-pool-c/pending-blocks` o
  `/tmp/spiral-pool-c-<pool>`), se registra en DB como `pending` con reward del
  `coinbasevalue`, y un hilo dedicado hace `submitblock` con reintento
  exponencial 5 s..5 min. Un nodo caído ya no pierde el bloque, y
  `submitblock` no bloquea los loops de shares. Un reconciliador cada 5 min
  persiste `confirmed`/`orphaned` en `blocks_<pool>`; la API informa
  confirmaciones y reward.
- **Vardiff (QW-02, QW-03, PR-03).** Habilitado por defecto (un `enabled:
  false` explícito sigue ganando), retarget por conteo (4x las shares
  esperadas no esperan `retargetTime`), factor de ramp x16 (x4 en régimen) y
  clamp `initial <= maxDiff`. Durante los primeros 120 s, exceder el rate
  limit sube la dificultad x64 (una vez por segundo) y descarta el mensaje en
  vez de cerrar la sesión; la gracia de 60 s acepta shares en vuelo de varios
  retargets. `d=` manual sigue pinneando la sesión.
- **Estadísticas (QW-04, QW-07, QW-08, QW-15, PR-05).** Ventanas exactas por
  buckets de 1 s (el anillo de 8192 ya no trunca d15), hashrate =
  suma(dificultad) x 2^32 / ventana (misma función para la API y `poolstats`,
  independiente de `initial_difficulty`), `networkHashrate`/`hashrate` desde
  `getmininginfo`, `blocksFound` desde la DB y `connectedpeers` reales en
  `poolstats`.
- **Observabilidad (QW-05, PR-02).** `/health` es readiness real (503 con
  `rpc_down`/`no_job`/`job_stale`/`db_down`), `/live` es liveness y `/ready`
  alias; `/metrics` expone shares por resultado, bloques, sesiones, workers,
  share rate, hashrate, antigüedad del job, RPC, cola/descartes de DB, best
  share, estado por nodo y switches. El watchdog marca `job_stale` a los
  120 s y baja `rpc_ok` tras 3 fallos consecutivos de GBT. Se agregó
  `sd_notify` (READY/WATCHDOG/STOPPING) para `WatchdogSec=30`.
- **Operación (QW-06, QW-11, QW-13, QW-14).** Unit systemd con
  `User=spiralpool` y sandbox (ProtectSystem=strict, capabilities vacías,
  etc.), `units/spiral-pool-c.logrotate` (daily, 14, copytruncate), shares
  aceptadas a DEBUG y `config.example.yaml` documenta api_token, TLS,
  varDiff, rateLimit, ioThreads, maxConnectionsPerIP y fee.
- **Protocolo (QW-09, QW-10, QW-16).** No se cuentan para el ban las shares
  low-diff (23) ni stale (21); cada `set_difficulty` va seguido de un
  `mining.notify` con `clean=false`; `ntime` se rechaza si es menor que
  `job.ntime` (ventana `[job.ntime, job.ntime+7200]`), lo que evita aceptar una
  share que el nodo rechazaría por MTP.
- **Multi-nodo (PR-04).** Orden `(priority asc, weight desc)`, estado por
  nodo, failover ante error de transporte con reintento en el siguiente nodo,
  retorno al primario a los 120 s y ZMQ suscripto a todos los nodos. La API
  expone `node_active`/`node_up`.

### Tests agregados

- `tests/unit.c`: vardiff ramp/forzado, hashrate por ventanas, buckets de
  tiempo, historia de jobs + armado de bloque desde un job histórico,
  política de ban, ntime hacia atrás y clasificación de bloques.
- `tests/client_test.py`: `notify` después de cada `set_difficulty` y ráfaga
  sobre el rate limit sin desconexión (con subida de dificultad).
- `tests/rpc_mock_test.py`: bloque spooled y reenviado tras una caída de
  `submitblock`, archivo de spool eliminado al aceptarse, `networkHashrate` y
  `/network` hashrate.
- `tests/failover_test.py`: nodo primario muerto, minado y job por el backup,
  métricas de nodo.
- `tests/notify_test.py`: READY=1 y WATCHDOG=1 llegan al `$NOTIFY_SOCKET`.
- `tests/unit_file_test.py`: User no-root, sandbox, logrotate y claves
  documentadas en el ejemplo.
- `tests/db_test.c`/`db_test.sh`: `connectedpeers` y update de estado de
  bloque.

### Gates (2026-12-17)

`make` sin warnings, `make test` OK, `make test-asan` OK, `make tsan` OK (0
reports), `make fuzz` 100 000 iteraciones (0 crashes), `make diff` 40 casos
(0 diferencias).

### Pendiente (documentado)

- PR-06 (retención/particionado/backup de DB): requiere acceso a la DB de
  producción y una política operativa; no se toca desde este repo.
- PR-07 (interop SV2 real): hace falta firmware/hardware SV2 que confíe en la
  authority key; los tests C↔C ya existen.
- PR-08 (sharding del set de duplicados): el envío de bloques ya salió del
  loop; el sharding necesita medición antes de cambiar una estructura caliente.
- PR-09 (PPLNS/FPPS): recomendación explícita del experto de esperar.
- PR-10 (consolidar procesos): no se justifica para un operador único; un
  standby frío cubre la disponibilidad.
- Métricas por sesión de vardiff y ventanas 1h/6h/1d/7d desde `poolstats`:
  quedan fuera de esta pasada (documentado en el review).
