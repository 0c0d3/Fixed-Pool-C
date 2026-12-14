# Cutover DGB al pool C

Documento operativo. Los scripts los ejecuta el usuario; el agente no los corre
contra producción.

## Cutover por moneda (P2)

```bash
sudo bash tests/final_prod_cutover.sh --coin DGB
sudo bash tests/final_prod_cutover.sh --coin BTC
sudo bash tests/final_prod_cutover.sh --coin BCH
sudo bash tests/final_prod_cutover.sh --coin XEC
```

`tests/final_prod_dgb.sh` sigue existiendo como wrapper de `--coin DGB`.
Recomendación: una moneda por vez, verificando el minero entre medio.

| Moneda | V1 | V2 | TLS | API panel | Unit del panel |
|---|---|---|---|---|---|
| DGB | 3335 | 6335 | 3445 | 8092 | dgbstratum-ui.service |
| BTC | 3334 | 6334 | 3444 | 8091 | btcstratum-ui.service |
| BCH | 3333 | 6333 | 3443 | 8090 | cashstratum-ui.service |
| XEC | 3336 | 6336 | 3446 | 8096 | xecstratum-ui.service |

Cada moneda tiene su propio proceso C y sus archivos:
`/etc/spiral-pool-c/<coin>.yaml`, `/var/lib/spiral-pool-c/<coin>.pid`,
`/var/log/spiral-c-<coin>-prod.log` (las claves Noise se comparten en
`/var/lib/spiral-pool-c/sv2-keys`).

Si la moneda ya fue cortada (pidfile vivo) el script lo detecta, avisa y no
hace nada. Si está deshabilitada en el Go pero el C no corre, avisa y sale sin
romper nada.

Al cortar una moneda, las OTRAS se verifican así: si siguen habilitadas en el
Go, OK; si están deshabilitadas, se acepta solo si su pool C las sirve
(`/var/lib/spiral-pool-c/<coin>.pid` vivo y, si responde, el API de esa
moneda). Así, cortar BTC con DGB ya en C no aborta. El health check de las
otras monedas acepta tanto la forma del panel Go (`synced` + `block_height`)
como la del API del C (`pools[].poolStats.blockHeight`).

Qué hace, en orden:

1. Backup completo en `/root/spiral-c-cutover-backup/<timestamp>/`:
   config del pool Go, unit y status de `spiralpool`, `DB-COMPAT` si existe,
   config/log del pool C.
2. Deshabilita **solo DGB** en el config Go (edición línea a línea; BTC/BCH/XEC
   quedan habilitadas y se verifican antes de reiniciar).
3. Reinicia `spiralpool` y espera salud de BTC/BCH/XEC consultando las APIs por
   moneda que usa el panel: `http://127.0.0.1:8091/api/stats` (BTC), `8090`
   (BCH), `8096` (XEC), exigiendo `synced: true` y `block_height > 0`, con
   reintentos cada 2 s hasta 120 s (el arranque de 3 coin pools tarda 30-60 s).
   Solo si `global.api_enabled` no es false se intenta además el endpoint
   global `http://127.0.0.1:<api_port>/api/pools` como fallback. La misma
   verificación se usa en el rollback.
4. Verifica que los puertos de DGB (3335/6335/3445) y el API (8092) estén libres.
5. Genera un config de producción para el C (DB real, nodo real, V1 3335,
   V2 6335, TLS 3445, API 8092) y arranca el pool C.
6. Verifica: API del panel DGB responde, altura del panel == altura del nodo
   DGB (±1), y el sitio `dgbsolo` responde HTTP 200.
7. Imprime el bloque exacto de ROLLBACK.

Cualquier error dispara el rollback automático: detiene el C, restaura el config
Go desde el backup, reinicia `spiralpool` y espera salud.

### Panel DGB (`dgbstratum-ui.service`)

El API del C escucha en 8092, el mismo puerto que el panel DGB
(`dgbstratum-ui.service`, una unit aparte del pool). Antes de arrancar el C:

- Si la unit está activa se detiene y su estado (activo + enabled) se guarda en
  `$BACKUP_DIR/dgb-ui.state`.
- Cada puerto (3335/6335/3445/8092) se reintenta hasta 20 s (1 s entre intentos)
  porque el apagado de la UI puede tardar en soltar el socket. Si un puerto
  sigue ocupado se imprime `ss -tlnp` con el proceso que lo retiene; si es
  `dgbstratum-ui` o un hijo suyo (cgroup), se vuelve a hacer
  `systemctl stop` + `systemctl kill --kill-who=all` y se reintenta. Recién
  entonces se aborta mostrando el PID/proceso.
- En el **rollback** se vuelve a arrancar si estaba activa; el flag `enabled`
  nunca se modifica.
- Si el cutover **tiene éxito**, `dgbstratum-ui.service` queda DETENIDA: el
  panel DGB pasa a ser servido por el API del pool C. Para volver al panel
  Python: `sudo systemctl start dgbstratum-ui.service` (después de detener el
  C).

### Permisos (importante)

La edición del YAML es atómica (temporal + rename), lo que puede perder el
dueño/grupo original. Por eso, **después de editar y después de restaurar un
backup**, el script fuerza `chown root:<grupo del pool>` + `chmod 640` antes de
reiniciar, detectando el usuario/grupo real desde la unit
(`systemctl show -p User -p Group`, override `SP_SERVICE_USER/SP_SERVICE_GROUP`).
Además verifica que el usuario del servicio pueda leer el config
(`runuser -u <user> -- test -r`) y aborta con mensaje claro si no.

Los archivos TLS (`/etc/ssl/spiral-stratum.{crt,key}`) se verifican antes de
empezar: si el usuario del pool no puede leerlos, el script aborta temprano con
el mensaje exacto y el comando de arreglo, en vez de fallar a mitad del cutover:

```bash
sudo chown root:spiralpool /etc/ssl/spiral-stratum.key
sudo chmod 640 /etc/ssl/spiral-stratum.key
```

### Rollback manual

```bash
sudo kill $(cat /var/lib/spiral-pool-c/dgb.pid) 2>/dev/null || true
sudo cp -a /root/spiral-c-cutover-backup/<timestamp>/config-prod.yaml /opt/spiralpool-test/config-prod.yaml
sudo systemctl restart spiralpool
sudo systemctl status spiralpool --no-pager
```

### Dry-run sin sudo

Edita una copia en sandbox, hace el backup y valida que DGB quede deshabilitada
sin tocar los otros tres; no reinicia servicios ni arranca el pool C:

```bash
SP_CUTOVER_DRY_RUN=1 SP_CUTOVER_BASE_DIR=/tmp/cutover-test bash tests/final_prod_cutover.sh --coin DGB
```

Probado en `tests/final_prod_local_test.py` (evidencia
`evidence/cutover/dry-run.log`). Lo que **no** se puede probar sin sudo: reinicio
real de `spiralpool`, salud del panel Go, arranque del C con DB real, altura del
nodo real y `dgbsolo` HTTP 200.

## V2 público para Braiins (P3)

El script `tests/v2_public_braiins.sh` imprime las instrucciones y el comando
exacto; `--run` levanta el túnel en primer plano:

```bash
bash tests/v2_public_braiins.sh
bash tests/v2_public_braiins.sh --run   # ssh -N -R 0.0.0.0:7435:127.0.0.1:6435 dgbpool-tunnel
```

En el VPS, la clave de `authorized_keys` debe tener
`permitlisten="0.0.0.0:7435"`. En el minero se carga:

```
stratum2+tcp://dgbsolo.duckdns.org:7435/<authority-pubkey-hex>
```

La pubkey sale de `authority.key` en `stratum_v2_key_dir` (solo se imprime la
mitad pública).

**Limitación del firmware Braiins:** si no permite configurar la authority key
del pool, rechazará nuestro certificado Noise NX (firmado por la autoridad
local). No es verificable sin hardware; alternativa: V1/TLS o un firmware SV2
configurable.

## Paridad del panel (P1)

El API del C expone en `/api/pools/<id>/stats` (y `/api/stats`) las ventanas
móviles que el panel Python agrega desde la DB: `d1/d5/d15`, `n1/n5/n15`,
`last_share`, `best_share`, `pool_diff` y `workers`, además de `blocks` y los
campos `poolStats` existentes. Diferencia documentada: las ventanas por worker
individual no se exponen (el panel las obtiene de `shares_<pool>`); `/api/users`
muestra las sesiones vivas con sus contadores. El dashboard completo consume
además endpoints del servicio Python (nodos, sistema, DigiDollar) que quedan
fuera del alcance del API del C.
