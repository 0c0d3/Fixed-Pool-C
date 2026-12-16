# Auditoría Sector 2 — Red, parsers, Stratum V1/V2 y Noise

Proyecto: `spiral-pool-c` (repo Fixed-Pool-C, C puro).
Base auditada: `HEAD = 7bc211b` (el árbol desplegado `adf83b7` difiere solo en
`CODE_OF_CONDUCT.md`; `src/` es idéntico).
Worktree de trabajo: `/tmp/opencode/audit-sector2` (no se modificó el árbol
compartido salvo este documento y `patches/audit-sector-2.patch`).

## Alcance

| Archivo | Líneas | Revisión |
|---|---|---|
| `src/stratum.c` / `src/stratum.h` | 2268 / 185 | parser de líneas y JSON, sesiones V1, subscribe/authorize/configure/suggest/submit, rate limit, baneo, timeouts, cierre, fuzz |
| `src/sv2_encoding.c` | 985 | reader/writer binario, header SV2, ~20 decoders/encoders, fuzz |
| `src/sv2_noise.c` / `src/sv2_noise.h` | 1653 / 84 | Noise NX Secp256k1+EllSwift, actos 2 y 3 opcional, framing cifrado, claves, token de autoridad |
| `src/sv2_session.c` | 1126 | sesión SV2: canales standard/extended, jobs, submits, vardiff, deadlines |
| `src/sv2.h` | 266 | constantes de protocolo y structs |
| `src/rpc.c` / `src/rpc.h` | 598 / 37 | HTTP(S) JSON-RPC al nodo, parseo de respuesta, TLS |

`src/dns*` no existe en este árbol: la resolución de nombres está dentro de
`rpc.c` (`getaddrinfo` en `tcp_connect`) y de `stratum.c`
(`create_listener`). No hay módulo DNS que auditar.

Fuera de alcance (otros sectores): `share.c`, `job.c`, `crypto.c`, `tls.c`,
`api.c`, `config.c`, `db*.c`, `vardiff.c`. Se leyeron sólo como contrato de sus
callers.

## Método

1. Lectura completa del sector, anotando candidatos con impacto.
2. Contraste de semántica con la referencia Go en `/tmp/opencode/go-ref`
   (`internal/stratum/server.go`, `internal/stratum/v1/handler.go`,
   `internal/stratum/v2/{server,session,noise,encoding,ellswift}.go`).
3. Reproducción: cliente C de test, sockets crudos, `socketpair` con handshake
   Noise real, y el fuzz harness del binario.
4. Fixes en el worktree con tests de regresión (los tests nuevos fallan en
   `HEAD` y pasan con el fix).
5. Gates finales: `make`, `make test`, `make test-asan`, `make tsan`,
   `make fuzz` (ver sección final).

Convención de evidencia: **hecho** = verificado leyendo el código o con un
reproducer que corre; **inferencia** = deducción razonada sin test directo.

## Resumen ejecutivo

No se encontró corrupción de memoria (desbordes, UAF, double free) en el
sector: ASAN/UBSAN + fuzz (100k oficiales y 1M adicionales con 5 semillas) y
TSAN quedaron limpios. Los hallazgos corregidos son de lógica/estado y de
disponibilidad: una tabla de canales SV2 con huecos, líneas vacías que
terminaban en baneo, ausencia total de deadlines en la sesión SV2, reintentos
sin tope en el I/O Noise, y tres detalles menores. Quedan divergencias con el
Go documentadas como riesgo residual.

## Tabla de hallazgos

| ID | Hallazgo | Severidad | Estado | Evidencia (HEAD) | Fix | Test |
|---|---|---|---|---|---|---|
| S2-01 | `find_channel()` acota el escaneo a `channel_count`, ocultando canales vivos tras `CloseChannel` | MEDIA | FIXED | `src/sv2_session.c:188-196`, `198-214`, `915-933` | escanear `SP_SV2_MAX_CHANNELS` | `tests/sv2_channel_test.c` |
| S2-02 | Línea vacía (`\n`, `\r\n`) cuenta como error de parseo y puede banear la IP | MEDIA | FIXED | `src/stratum.c:1244-1252`, `1209-1216` | ignorar mensaje vacío | `tests/client_test.py` |
| S2-03 | Sesión SV2 sin deadline pre-setup ni de inactividad | MEDIA | FIXED | `src/sv2_session.c:1058-1113` | 10 s pre-setup + `conn_timeout_s` ocioso | `tests/sv2_timeout_test.c` |
| S2-04 | `read_full`/`write_full` reintentan `EAGAIN` sin límite (slowloris / peer que no lee) | MEDIA | FIXED | `src/sv2_noise.c:104-160` | 30 s sin progreso | revisión + fuzz/sv2 |
| S2-05 | `SetCustomTarget` con target inválido fija `manual_diff` y apaga vardiff | BAJA | FIXED | `src/sv2_session.c:898-905` | fijar `manual_diff` sólo si el target se convierte | `tests/sv2_channel_test.c` |
| S2-06 | Log de share duplicada imprime el puntero `json_object*` como id | BAJA | FIXED | `src/stratum.c:908-911` | serializar el id | revisión |
| S2-07 | El fuzz nunca agregaba `\n` a las líneas de submit sintéticas | BAJA | FIXED | `src/stratum.c:2257-2259` | terminarlas siempre que quepan | fuzz |
| S2-08 | Se usa `ref->difficulty` después de que vardiff pueda desalojar esa entrada | BAJA | FIXED | `src/sv2_session.c:732` | snapshot antes del retarget | revisión |
| S2-09 | Decoders SV2 aceptan bytes extra al final del payload | INFO | ABIERTO | `src/sv2_encoding.c` (p.ej. `657-669`) | — | — |
| S2-10 | Frame máximo por sesión SV2 = 256 KiB < 1 MiB del protocolo | INFO | ABIERTO | `src/sv2_session.c:25` vs `src/sv2.h:12` | — | — |
| S2-11 | Divergencias V1 con Go en authorize/submit (re-auth, worker del submit, >6 params) | INFO | ABIERTO | `src/stratum.c:645-661`, `830-861` | — | — |
| S2-12 | El contador de baneo mezcla parse errors con shares inválidas; el rate limit no banea | INFO | ABIERTO | `src/stratum.c:890`, `1141`, `1211`, `1194-1198` | sólo S2-02 | — |
| S2-13 | Version rolling SV2 no descuenta bits fijados por el daemon (V1 sí) | INFO | ABIERTO | `src/sv2_session.c:355-357` vs `src/stratum.c:1084-1086` | — | — |
| S2-14 | Bans por string de IP sin normalizar (IPv4 vs IPv4-mapeada) | INFO | ABIERTO | `src/stratum.c:400-431`, `116-135` | — | — |
| S2-15 | Archivos de clave SV2 preexistentes no se validan por permisos | INFO | ABIERTO | `src/sv2_noise.c:1007-1031` | — | — |
| S2-16 | Sonda act3 agrega hasta ~3 s de latencia por conexión SV2 | INFO | ABIERTO (diseño) | `src/sv2_noise.c:1276-1348` | — | — |

## Detalle

### S2-01 (MEDIA, FIXED) — `find_channel` con slots dispersos

**Hecho.** Los canales SV2 viven en un array fijo de 10 slots
(`SP_SV2_MAX_CHANNELS`, `src/sv2_session.c:23`, `77`). `alloc_channel()`
devuelve el primer slot libre (`198-214`) y `handle_close_channel()` libera el
slot pedido (`915-933`), con lo que el array queda con huecos. Pero
`find_channel()` iteraba `i < s->channel_count` (número de canales vivos,
`188-196`).

Secuencia reproducible: abrir canal A (slot 0, id 1), abrir B (slot 1, id 2),
cerrar A → `channel_count == 1`; a partir de ahí `find_channel(2)` sólo mira
el slot 0 y devuelve NULL. Los `SubmitShares`/`UpdateChannel`/`SetCustomTarget`
del canal B se rechazan como `invalid-channel-id` aunque B siga recibiendo
jobs (`check_jobs` sí recorre todos los slots).

**Go de referencia.** `Session.channels` es un `map[uint32]*Channel`
(`internal/stratum/v2/session.go:101-102`) y `GetChannel` busca por id
(`255-259`): no existe el concepto de hueco.

**Fix.** Recorrer `SP_SV2_MAX_CHANNELS`.

**Test.** `tests/sv2_channel_test.c` incluye `sv2_session.c` para acceder a los
helpers estáticos, simula el cierre del slot 0 y exige que el canal 2 siga
visible y que un slot reutilizado no oculte a otro. En `HEAD` falla
(`channel 2 is invisible...`), con el fix pasa.

### S2-02 (MEDIA, FIXED) — Líneas vacías → baneo

**Hecho.** En `session_feed`, al recibir `\n`, se recorta un `\r` opcional y se
llama igual a `session_handle_line` aunque `n == 0` (`src/stratum.c:1244-1252`
en HEAD). El parser JSON de una línea vacía falla, suma `invalid_count`
(`1209-1216`) y, con `banning.enabled`, banea la IP al llegar a
`invalidSharesThreshold` (default 10) cerrando la sesión. Muchos firmwares
mandan `\n` como keepalive: un minero sano podía quedar baneado en 10 s.

Reproducido con socket crudo: 5 líneas vacías → 5 respuestas
`-32700 Parse error` (3 visibles antes del cierre por umbral 3) y el
`mining.subscribe` posterior ya no responde (conexión cerrada).

**Go de referencia.** El read loop descarta los mensajes vacíos:
`if len(msg) == 0 { continue }` (`internal/stratum/server.go:669`).

**Fix.** Descartar la línea vacía (tras quitar `\r`) sin parsear ni contar.

**Test.** `tests/client_test.py`, caso "empty keepalive lines are ignored":
manda 12 líneas vacías y un subscribe, y exige que no llegue ningún error
antes de la respuesta. En HEAD falla; con el fix pasa.

### S2-03 (MEDIA, FIXED) — Sesión SV2 sin deadlines

**Hecho.** `sp_sv2_session_run()` (HEAD `src/sv2_session.c:1058-1113`) sólo
hacía `poll(fd, POLLIN, 1000)` en bucle: nunca llamaba `recv()` si no había
datos, así que el `SO_RCVTIMEO` de 60 s no podía expirar. Una conexión que
completa el handshake Noise y no manda nada (o que hace setup y queda ociosa)
mantiene el hilo y el slot de `max_connections` para siempre.

**Go de referencia.** `PreSetupTimeout` de 10 s hasta SetupConnection y
`ReadTimeout` de 5 min después, refrescados por mensaje
(`internal/stratum/v2/server.go:112-114`, `343-346`, `390-396`).

**Fix.** Deadline de 10 s para el setup y timeout ocioso por
`coin->conn_timeout_s` (default 600 s) medido desde el último frame recibido.

**Test.** `tests/sv2_timeout_test.c`: `socketpair`, handshake Noise real
C↔C, `SetupConnection`, respuesta OK y luego silencio, con
`conn_timeout_s = 2`. Exige que el servidor cierre (`read_frame` con EOF) en
≤ 8 s. En HEAD falla (`idle SV2 session still open after 8s`), con el fix
pasa en ~3 s.

### S2-04 (MEDIA, FIXED) — Reintentos sin tope en el I/O Noise

**Hecho.** `read_full`/`write_full` (HEAD `src/sv2_noise.c:104-160`) ante
`EAGAIN` hacían `poll(..., 10000)` y reintentaban para siempre. Un peer que no
lee (buffer de envío lleno) o que gotea bytes mantiene el hilo de sesión
indefinidamente. El path V1 ya tenía un tope de 30 s sin progreso (SP-17,
`src/stratum.c:141-237`), el SV2 no.

**Go de referencia.** Deadline absoluto de 30 s en el handshake Noise
(`internal/stratum/v2/noise.go:372`, `448`) y deadlines de read/write por
mensaje (`v2/server.go:390-396`, `WriteTimeout` 30 s).

**Fix.** Límite de 30 s sin progreso en ambos helpers.

**Test.** Revisión; `sv2_test.py`/`sv2_interop_local_test.py` y el fuzz lo
ejercitan. **Residual (inferencia):** al ser un límite por progreso y no
absoluto, un peer que envíe 1 byte cada <30 s todavía puede extender la
conexión; cerrarlo del todo requiere un deadline absoluto propagado a
`read_full` (mismo caso que el slowloris de V1, que sí es absoluto por línea).

### S2-05 (BAJA, FIXED) — `SetCustomTarget` inválido apaga vardiff

**Hecho.** En `handle_set_custom_target` (HEAD `src/sv2_session.c:898-905`)
`ch->manual_diff = 1` se ejecutaba antes de convertir el target. Con un target
todo cero, `target_to_difficulty` falla, la función retorna, pero el canal queda
pinnado sin vardiff, contradiciendo el comentario inmediatamente anterior.

**Go de referencia.** Valida `target.Sign() > 0` y recién después toca el
estado del canal (`internal/stratum/v2/server.go:1031-1050`).

**Fix.** Mover `manual_diff = 1` después de la conversión exitosa.

**Test.** `tests/sv2_channel_test.c`: target cero → `manual_diff` debe seguir 0.
En HEAD falla, con el fix pasa.

### S2-06 (BAJA, FIXED) — Id de share duplicada logueado como puntero

**Hecho.** `(long long)id` donde `id` es `json_object *` (`src/stratum.c:908-911`)
imprime la dirección del objeto, no el id JSON. Sólo afecta logging.

**Fix.** Serializar el id (`json_object_to_json_string_ext`).

### S2-07 (BAJA, FIXED) — Fuzz sin terminador en el modo submit

**Hecho.** Tras generar el mensaje, el `\n` se agregaba sólo `if (mode < 90)`
(`src/stratum.c:2257-2259`), justo el modo `>= 90` es el que arma un
`mining.submit` sintético. Esa línea nunca se parseaba como mensaje (quedaba
pendiente y se mezclaba con la siguiente). Reduce cobertura del path de submit.

**Fix.** Agregar `\n` siempre que haya lugar.

### S2-08 (BAJA, FIXED) — `ref` después del retarget

**Hecho.** En el camino de share aceptada, `retarget_channel()` puede llamar
`send_job_to_channel()` → `add_job()`, que al llenarse el ring de 32 jobs
desaloja la entrada más vieja (`src/sv2_session.c:226-255`). Después se leía
`ref->difficulty` para el `new_shares_sum` del `SubmitShares.Success`
(HEAD `732`). No es UAF (el array sigue vivo) pero puede reportar la dificultad
de otro job.

**Fix.** Snapshot de `ref->difficulty` apenas se encuentra el job.

### S2-09 (INFO, abierto) — Decoders toleran bytes extra

**Hecho.** Por ejemplo `sp_sv2_decode_submit_standard` con 25 bytes (uno de
más) devuelve 0 (`src/sv2_encoding.c:657-669`): ningún decoder exige
`r.pos == r.len` al final. **Inferencia:** el spec SV2 define longitudes
exactas, pero el Go de referencia también ignora el sobrante
(`internal/stratum/v2/encoding.go`, p.ej. `DecodeSubmitSharesStandard`), así
que no es una divergencia y no hay impacto de memoria. Queda documentado.

### S2-10 (INFO, abierto) — Cap de frame por sesión

**Hecho.** `SP_SV2_SESSION_MAX_MSG` es 256 KiB (`src/sv2_session.c:25`) y
`sp_sv2_noise_read_frame` rechaza frames mayores a ese buffer, mientras el
protocolo/Go permiten `MaxMessageSize = 1 MiB` (`src/sv2.h:12`;
`internal/stratum/v2/types.go:28`). Los mensajes de minero reales miden
decenas de bytes, así que el impacto práctico es bajo; un mensaje legítimo de
entre 256 KiB y 1 MiB sería descartado.

### S2-11 (INFO, abierto) — Divergencias V1 con Go

**Hecho.**
- C permite re-`authorize` y cambia `s->worker` (`src/stratum.c:645-655`);
  Go exige `subscribe` previo y bloquea la identidad tras la primera
  autorización (`internal/stratum/v1/handler.go:228-260`).
- C exige que el nombre del worker del `submit` coincida con el autorizado y
  si no responde 24 (`src/stratum.c:856-861`); Go no compara ese parámetro.
- C rechaza `params` con más de 6 elementos (`830-834`); Go ignora extras.

**Inferencia:** impacto de compatibilidad, no de seguridad; un proxy que
reescriba el worker podría ver rechazos que el Go aceptaría.

### S2-12 (INFO, abierto) — Semántica del baneo

**Hecho.** `invalid_count` se incrementa por shares rechazadas
(`src/stratum.c:890`), requests inválidos (`1141`, `1148`), errores de parseo
(`1211`) y cola no-whitespace (`1227`). En cambio, al superar el rate limit
sólo se envía error y se cierra (`1194-1198`), sin banear. `docs/DESIGN.md:120-121`
describe el baneo justamente al superar el rate limit. Go banea desde el
rate limiter (`internal/security/ratelimiter.go:217-218`), no por JSON
inválido. S2-02 elimina el caso más dañino (keepalives), pero la mezcla de
contadores sigue.

### S2-13 (INFO, abierto) — Version rolling SV2 y bits del daemon

**Hecho.** V1 limpia de la máscara los bits ya fijados por el template
(`src/stratum.c:1084-1086`, hallazgo previo SP-12). SV2 usa
`coin->version_mask` directo (`src/sv2_session.c:355-357`). Si el daemon fija
un bit dentro de la máscara BIP320 y el minero lo rueda, su header difiere del
que reconstruye el pool (share.c OR-ea los bits sobre `job->version`) y el
share se rechaza. **Inferencia:** el pool no puede corregirlo (el hash del
minero ya es otro); es riesgo de interop del firmware.

### S2-14 (INFO, abierto) — Bans por string de IP

**Hecho.** `peer_ip()` guarda la representación textual de `inet_ntop`
(`src/stratum.c:116-135`) y la tabla compara con `strcmp`
(`400-431`). Una misma máquina puede aparecer como `1.2.3.4` o
`::ffff:1.2.3.4` según el socket, y el ban no cubriría la otra forma.
**Inferencia:** impacto bajo; además el ban por IP afecta a todo un NAT.

### S2-15 (INFO, abierto) — Permisos de claves SV2 existentes

**Hecho.** El directorio se crea 0700 y las claves nuevas 0600
(`src/sv2_noise.c:1033-1069`, `1113`), pero `read_key_file` (`1007-1031`) no
valida los permisos de un archivo preexistente: una clave 0644 se acepta en
silencio. Riesgo operativo, no de memoria.

### S2-16 (INFO, diseño) — Latencia de la sonda act3

**Hecho.** `sp_sv2_noise_server` espera hasta 2 s (`poll`) + 1 s (acumular
80 bytes) para decidir si el cliente manda act3 (`src/sv2_noise.c:1276-1348`).
Go no soporta act3 como responder y no espera. Es el precio de interoperar
con SRI/Braiins; acotado por conexión.

## Comparación con la referencia Go (resumen)

| Área | Go | C | Veredicto |
|---|---|---|---|
| Tabla de canales SV2 | `map[uint32]*Channel` | array fijo + huecos | S2-01 corregido |
| Deadlines SV2 | pre-setup 10 s, read 5 min, write 30 s | ahora 10 s / `conn_timeout_s` / stall 30 s | S2-03/S2-04 |
| Handshake Noise | deadline absoluto 30 s | stall 30 s por progreso | residual |
| Líneas vacías V1 | se descartan | se descartan (fix) | S2-02 |
| Rate limit / baneo | ban desde el rate limiter | ban por contadores mixtos | S2-12 residual |
| Authorize/submit V1 | subscribe previo, identidad fija, worker del submit ignorado | re-auth libre, worker exigido | S2-11 residual |
| Prefijos extranonce | standard 12 / extended 4+8 | standard 12 / extended 4+8 | equivalente |
| Job extended | coinbase1/coinbase2 crudos | coinbase1/coinbase2 crudos | equivalente |
| Certificado Noise | SHA256(version LE16 ‖ from LE32 ‖ after LE32 ‖ static_x) | idéntico | equivalente |

## Sanitizers y fuzzing

- `make fuzz` (100 000 iteraciones, semilla 1, ASAN+UBSAN): limpio.
- Fuzz adicional 200 000 × semillas {1,2,3,11,42} y 300 000 × semilla 7
  (ASAN+UBSAN, `detect_leaks=1`): limpio, sin crashes ni leaks.
- `make test-asan`: pasa.
- `make tsan`: pasa (suite completa, sin reportes de ThreadSanitizer).
- `make test`: pasa.

No se afirma ausencia de bugs: el fuzz sólo cubre lo que el harness genera y
los sanitizers no ven carreras lógicas ni agotamiento de recursos.

## Riesgos residuales

1. **Deadline por progreso, no absoluto** en el I/O Noise (S2-04): un peer que
   gotea bytes puede retener un hilo más de 30 s. Requiere propagar un deadline
   a `read_full`/`write_full`.
2. **Sesión SV2 ociosa con `conn_timeout_s = 0`**: el timeout de inactividad
   se saltea si el operador lo desactiva (mismo criterio que V1); sólo queda el
   deadline de setup de 10 s.
3. **Capa de baneo** (S2-12/S2-14): contadores mezclados, sin normalización de
   IP, y NAT compartido. Es política, no un fallo de memoria.
4. **Version rolling SV2** (S2-13) con daemons que fijan bits dentro de la
   máscara BIP320.
5. **Compatibilidad V1** (S2-11) con proxies que reescriben workers o mandan
   parámetros extra.
6. **Frames SV2 > 256 KiB** (S2-10) se descartan aunque el protocolo permita
   1 MiB.
7. **Decoders laxos** (S2-09): bytes sobrantes aceptados, igual que el Go.
8. **Sonda act3** (S2-16): hasta ~3 s de latencia por conexión cuando el primer
   mensaje del cliente mide < 80 bytes.

## Anexo: cambios entregados

Patch: `patches/audit-sector-2.patch` (contra `HEAD = 7bc211b`).

- `src/stratum.c`: S2-02, S2-06, S2-07.
- `src/sv2_session.c`: S2-01, S2-03, S2-05, S2-08.
- `src/sv2_noise.c`: S2-04.
- `Makefile`: reglas de `sv2_channel_test` y `sv2_timeout_test` dentro de `test`.
- `tests/sv2_channel_test.c` (nuevo): S2-01, S2-05.
- `tests/sv2_timeout_test.c` (nuevo): S2-03.
- `tests/client_test.py`: S2-02.

Reproducir en un worktree limpio:

```sh
git -C <proyecto> worktree add /tmp/opencode/audit-sector2 HEAD
cd /tmp/opencode/audit-sector2
git apply <proyecto>/patches/audit-sector-2.patch
make -j && make test && make test-asan && make tsan && make fuzz
```

