# Provisionador MQTT (Lightsail)

Alta idempotente de `mqtt_<device_id>` + ACL. No reescribe el ACL base y no retira otros Masters.

## Instalar en la VM

```bash
sudo mkdir -p /opt/hidrowave-mqtt-provisioner
sudo cp index.js provision.js package.json /opt/hidrowave-mqtt-provisioner/
sudo cp .env.example /opt/hidrowave-mqtt-provisioner/.env
# editar PROVISION_TOKEN (>=16 chars)
sudo cp hidrowave-mqtt-provisioner.service /etc/systemd/system/
sudo systemctl daemon-reload
sudo systemctl enable --now hidrowave-mqtt-provisioner
```

Railway llama `POST /provision` con `Authorization: Bearer $PROVISION_TOKEN`.

Abrir el puerto `PROVISION_PORT` solo hacia Railway, no a `0.0.0.0/0` si se puede restringir.

No usar `align-broker-production.sh` en este flujo.
