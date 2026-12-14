# FIXES - auditoría spiral-c

Base: `/home/e/Descargas/spiral-c-audit/REPORT.md` (SPC-01..SPC-28 + INFO
SPC-I1..I8). Todos los IDs tienen estado y evidencia. No hay ningún hallazgo
abierto sin justificación.

## Verificación final

| Gate | Resultado |
|---|---|
| `make` release (`-Wall -Wextra -Werror`, PIE/RELRO/NOW/FORTIFY=3) | OK |
| `make test` (unit + Stratum + mock RPC + multipuerto + TLS + API + DB) | OK |
| `make test-asan` (mismas pruebas con ASan/UBSan/LSan) | OK |
| `make tsan` (stress de sesiones y rebroadcast) | Sin reports de TSan |
| `make fuzz` (100 000 iteraciones ASan+UBSan) | `crashes=0` |
| `make bench` | ~145 k shares/s, ~6.9 µs/share (ver RESULT.md) |

Logs en `evidence/`. TSan se corrió con `setarch -R` como indica la auditoría.

## Hallazgos

| ID | Sev | Estado | Fix aplicado | Evidencia |
|---|---|---|---|---|
| SPC-01 | ALTA | **FIXED** | El listener crea el hilo con `PTHREAD_CREATE_DETACHED` y nunca vuelve a tocar `s` tras `pthread_create`; se eliminó `s->thread` y el `pthread_detach` sobre memoria potencialmente liberada. | `stratum.c` (listen_thread); TSan stress 8s sin warnings. |
| SPC-02 | ALTA | **FIXED** | `api_bind_address` debe ser un literal IPv4; si no, error explícito y salida. Se bindea exactamente ese valor (`0.0.0.0` solo si se pide explícitamente). | `api.c` (sp_api_start); `tests/api_test.py` con `::1` → exit != 0 y mensaje "not an IPv4 address". |
| SPC-03 | MEDIA | **FIXED** | El chequeo de scriptSig (≤100 B) ocurre antes de escribir el push del extranonce; el push de altura usa `sp_script_num_push` con límite de buffer. | `job.c`; `tests/rpc_mock_test.py` con `coinbase_text` de 122 chars: no crash, log "scriptSig"; corrido bajo ASan. |
| SPC-04 | MEDIA | **FIXED** | `sp_pool_broadcast_job` toma un snapshot de sesiones con refcount bajo lock y hace el I/O fuera de `sessions_lock`. | `stratum.c`; TSan stress con 3081 conexiones y rebroadcast cada 1s. |
| SPC-05 | MEDIA | **FIXED** | `closing`, `tls_ready`, `subscribed`, `authorized`, contadores → atómicos; `worker`, `useragent`, `difficulty`, `en2_size`, `version_mask`, `session_count` → `sessions_lock`; `last_activity` atómico monotónico. | TSan stress: 0 reports (antes: 2). |
| SPC-06 | MEDIA | **FIXED** | `sp_tls_read/write` devuelven `-2` (would-block), `-1` (fatal), `0` (close); el hilo de sesión decide por código, nunca por `errno`. | `tls.c`, `stratum.c` (session_thread); TLS test. |
| SPC-07 | MEDIA | **FIXED** | Handshake TLS con deadline absoluto de 10 s; idle con `CLOCK_MONOTONIC`; línea parcial >30 s se descarta (slowloris). | `tls.c` (sp_tls_accept), `stratum.c`. |
| SPC-08 | MEDIA | **FIXED** | Refcount por sesión + `live_sessions`; `sp_pool_stop` espera hasta 120 s y devuelve si drenó; `main` no libera DB/logger/pools si no drenó (`_exit`). | `stratum.c`, `main.c`. El caso de sesión atascada no se reprodujo dinámicamente; verificado por revisión. |
| SPC-09 | MEDIA | **FIXED** | `sp_job_submit_block` recibe la versión final validada (`r.version`) y la usa en el header. | `job.c`, `stratum.c`; `rpc_mock_test.py` con version-rolling: el header minado coincide con el enviado. |
| SPC-10 | MEDIA | **FIXED** | `submitblock` recibe el snapshot validado y verifica `seq`/`id` contra el job actual; si rotó, rechaza como stale. | `job.c` (sp_job_submit_block), `stratum.c`. Ventana de carrera no reproducible en test; verificado por código. |
| SPC-11 | MEDIA | **FIXED** | `tls_verify` default **1**, mínimo TLS 1.2, SNI; opt-out explícito con warning en log. | `config.c`, `rpc.c`. |
| SPC-12 | MEDIA | **FIXED** | `sslmode` configurable (default `verify-full`), `statement_timeout` vía options, acquire con timeout de 10 s, `PQreset` fuera del lock, host path ⇒ Unix socket nativo. | `db.c`, `config.c`; `tests/db_test.sh` corre TCP y Unix socket contra PostgreSQL efímero. |
| SPC-13 | MEDIA | **FIXED** | Token opcional (`api_token`, header `X-API-Key` o `Bearer`), CORS solo si `api_cors_origin` está configurado (sin `*` por default); dashboard lee `localStorage.apiToken`. | `api.c`, `dashboard/dashboard.html`; `tests/api_test.py` (401/200, CORS). |
| SPC-14 | BAJA | **FIXED** | Fallo de `sp_pool_start` → `sp_pool_stop` antes de `sp_pool_destroy`; orden de cleanup en `main` corregido. | `main.c`, `stratum.c`. |
| SPC-15 | BAJA | **FIXED** | `send()`/`sendmsg()`/`send()` RPC que devuelven 0 se tratan como error y cierran. | `stratum.c` (session_raw_write), `rpc.c` (plain_write_all). |
| SPC-16 | BAJA | **FIXED** | `coin_column`/`block_coin_column` con `__atomic_load/store_n`. | `db.c` (grep sin accesos directos). |
| SPC-17 | BAJA | **FIXED** | BIP34 con CScriptNum minimal (`sp_script_num_push`, incluye byte de signo) y sin tope de 24 bits. | `crypto.c`; `tests/unit.c` vectores 0,1,127,128,255,256,0x7fffff,0x800000. |
| SPC-18 | BAJA | **FIXED** | `node_count` verificado antes de `nodes[0]` en `sp_pool_init` y en `main`. | `stratum.c`, `main.c`. |
| SPC-19 | BAJA | **FIXED** | `sp_log_sanitize` reemplaza bytes de control en salida texto (JSON ya escapa). | `log.c`; `tests/unit.c`. |
| SPC-20 | BAJA | **FIXED** | `sp_config_wipe_secrets` al salir y `OPENSSL_cleanse` de la password RPC al destruir el pool. Política de core dumps del sistema no se modifica. | `config.c`, `stratum.c`, `main.c`. |
| SPC-21 | BAJA | **FIXED** | Dashboard con `O_NOFOLLOW`, `fstat` (solo regular file), tope 8 MiB y lectura por fd. | `api.c`; `tests/api_test.py` (symlink → 404). |
| SPC-22 | BAJA | **FIXED** | Flags fijos en Makefile: `-fPIE -pie -Wl,-z,relro,-z,now -fstack-protector-strong -fstack-clash-protection -D_FORTIFY_SOURCE=3`; target `test-asan` para integración con ASan. | `Makefile`; `readelf`/`file` del binario. |
| SPC-23 | BAJA | **FIXED** | `sp_pool_stop` hace `shutdown()` del listen fd para despertar el poll, luego join y recién ahí `close()`; el hilo no cierra el fd. | `stratum.c`. |
| SPC-24 | BAJA | **FIXED** | Máscara BIP310 negociada en `mining.configure` (intersección con la del coin) y bits aplicados con semántica *replace*: `(version & ~mask) \| (bits & mask)`. Nota: el Go usa OR por un incidente documentado; aquí se sigue BIP310 como pide la auditoría. | `stratum.c` (handle_configure/handle_submit), `share.c`; `rpc_mock_test` con version rolling. |
| SPC-25 | BAJA | **FIXED** | Dedup global del pool: ring de 4096 claves con mutex, clave = SHA256d(en1 \|\| job \|\| en2 \|\| ntime \|\| nonce \|\| version). | `share.c` (`sp_dup_check_and_add_ex`), `stratum.c`. |
| SPC-26 | BAJA | **FIXED** | `auth_b64[516]` para user 127 + password 255. | `rpc.c`; `rpc_mock_test.py` con credenciales al máximo, verificadas por el nodo simulado. |
| SPC-27 | BAJA | **WONTFIX** | Ignorar claves YAML desconocidas es requisito para aceptar el config completo de Spiral (el Go tiene decenas de secciones que este port aún no implementa). Rechazarlas haría inusable el binario con el config de producción. Documentado en DESIGN.md. | `config.c`; justificación de compatibilidad. |
| SPC-28 | BAJA | **FIXED** | Chequeos de NULL en los roots de las respuestas API; fallo de `sp_rpc_init` ahora se loguea; orden de init/cleanup del pool con labels. OOM exhaustivo no es testeable de forma determinista. | `api.c`, `stratum.c`; revisión. |

## INFO

| ID | Estado | Acción / justificación |
|---|---|---|
| SPC-I1 (fuzz angosto) | **FIXED** | Corpus ampliado (configure con máscara, submit con version bits, authorize vacío/`d=` extremo, escapes unicode, tipos incorrectos, números enormes, métodos desconocidos) + mutaciones y líneas sobredimensionadas. |
| SPC-I2 (higiene de repo) | **FIXED** | `.gitignore` con `build/`, objetos, logs y `SUPERVISOR.md` (marcado como no publicable). `LICENSE` queda como decisión pendiente del usuario (no se inventó una licencia). |
| SPC-I3 (extranonce1) | **WONTFIX** | 4 bytes es lo que espera el wire V1; colisión recién a los 2^32 conexiones. Documentado. |
| SPC-I4 (límites globales) | **FIXED** | Límite por IP (`maxConnectionsPerIP`, default 32) y cota global documentada (`monedas × maxConnections`); tabla de bans de 256 IPs documentada. |
| SPC-I5 (hash en DB) | **FIXED** | El hash del bloque ahora se persiste (hex display). El hash de share no se guarda porque el schema Go no tiene esa columna. |
| SPC-I6 (ntime overflow) | **FIXED** | Comparación en `uint64_t`; test unitario con `job.ntime = 0xffffff00` (valor envuelto rechazado). |
| SPC-I7 (API sin auth) | **FIXED** | Cubierto por SPC-13: token opcional y CORS restringido. |
| SPC-I8 (RPC init silencioso) | **FIXED** | `sp_pool_init` loguea el motivo cuando falla `sp_rpc_init`. |

## No verificable dinámicamente (honestidad)

- SPC-08/SPC-10 dependen de timing con sesiones atascadas o rotación de job en
  la ventana exacta: se verificaron por revisión de código y TSan, no con una
  reproducción forzada.
- El OOM exhaustivo (SPC-28) no se puede inyectar de forma determinista.
- La aceptación de bloques contra un nodo XEC real sigue sin probarse (no hay
  nodo en el entorno); sí se prueba el flujo completo contra un nodo JSON-RPC
  simulado.
