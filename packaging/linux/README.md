# OpenNote Linux package

From the source checkout, run `make package-linux`. Extract `build/opennote-linux-<arch>.tar.gz` into a location where you keep applications. The archive contains a prebuilt server, a desktop client and its assets, an optional browser gateway, example configurations, a systemd unit, and third-party notices.

Build the archive on the Linux distribution and architecture you intend to support. The client uses the system GLFW and OpenGL libraries and needs an X11 or WSLg display. Both binaries use the system OpenSSL libraries, and the server uses SQLite. Use `ldd` on the binaries to check that the host provides their runtime dependencies.

## Launch the desktop client

Run the extracted `OpenNoteClient` from any working directory. Enter a hostname or IPv4 address and port. You can also pass `HOST [PORT]` to connect automatically. The launcher stores client settings under `${XDG_CONFIG_HOME:-$HOME/.config}/opennote`. To carry forward your existing preferences, copy the old `settings.json` to that directory before the first packaged launch. Set `OPENNOTE_CONFIG_DIR` for an alternate client settings directory.

## Configure the server

The packaged server accepts `--config /path/to/server.json`. Use the bundled [example configuration](server.json) when setting up a persistent service. Relative file paths resolve from the configuration file's directory.

| Field | Purpose |
| --- | --- |
| `listen_address`, `port` | IPv4 board listener, defaulting to `127.0.0.1:5432` |
| `trusted_lan` | Set to `true` to enable plaintext board sessions on a non-loopback bind |
| `advertised_host`, `advertised_port` | Optional client-facing coordinates to publish in status. The port defaults to the board port |
| `database_path` | SQLite state, defaulting to `opennote.db` beside the configuration |
| `log_path` | File to append to, or `null` for console output only |
| `status_path` | Optional local JSON file with the current server status |
| `admin` | Optional local dashboard. Defaults to `127.0.0.1:8090` when enabled |
| `discovery.display_name` | Optional LAN advertisement name. Use up to 63 bytes of single-line text |
| `tls.certificate`, `tls.private_key` | PEM certificate chain and private key for the authenticated board listener |
| `legacy_owner` | Existing account that receives ownership of boards during the first upgrade to TLS |
| `session_seconds` | Sign-in lifetime in seconds, from 5 to 86400. Defaults to eight hours |

Positional arguments `PORT [LISTEN_ADDRESS]` override the configuration's board listener values. Use `--trusted-lan` or `trusted_lan` to allow anonymous plaintext board sessions on a non-loopback address within a trusted network.

When configured, the server writes an atomic status snapshot once the database and listener are ready. It includes `state`, `pid`, `board_listener`, `share_endpoint`, `share_scope`, `connected_clients`, `saved_boards`, `database_path`, and `last_backup`. A configured share address takes precedence and each TLS endpoint carries `"tls": true`. The snapshot refreshes about once a second when values change.

### Local dashboard

Add `"admin": {"listen_address": "127.0.0.1", "port": 8090}` to the server configuration. From the server host, open `http://127.0.0.1:8090/`. The dashboard uses `GET /api/status` and shows readiness, the board listener, a copyable connection address, client and board counts, the database location, and the last backup result. The admin listener accepts IPv4 loopback addresses and requires a matching local Host header.

### Nearby servers

Install Avahi on the Linux server and desktop client if you use discovery.

```sh
sudo apt install avahi-daemon avahi-utils
```

Set `"discovery": {"display_name": "Studio OpenNote"}` on a server with a reachable LAN listener. Avahi advertises `_opennote._tcp` with the name, port, and protocol and transport hints. In the desktop Connect screen, select **Nearby servers**, then select the server. TLS results prefill the secure profile and prompt you to sign in. Publish a certificate-matching name through `advertised_host` for TLS discovery when the certificate uses a DNS identity.

Both devices need local multicast on the same network. WSL discovery depends on its networking mode and multicast reachability. Enter the host and port manually if discovery is unavailable. [WSL networking modes](https://learn.microsoft.com/en-us/windows/wsl/networking)

### Authenticated board access

Provision accounts on the host as the same operating-system user that runs the service. Stop the server before running the account command. Enter a password when prompted.

```sh
./OpenNoteServer --config server.json --add-user owner
./OpenNoteServer --config server.json --add-user teammate
```

Use a certificate for the DNS name or IP that clients enter and set `advertised_host` to that name or IP. Add the TLS settings to the server configuration. The example below assigns older anonymous boards to the `owner` account. For a new database, you can omit `legacy_owner`.

```json
{
  "listen_address": "0.0.0.0",
  "port": 5432,
  "advertised_host": "notes.example.org",
  "database_path": "opennote.db",
  "legacy_owner": "owner",
  "tls": {
    "certificate": "notes-fullchain.pem",
    "private_key": "notes-key.pem"
  }
}
```

Back up an existing database before its first authenticated start. The upgrade assigns ownership transactionally and preserves board IDs and contents. Once upgraded, the database requires TLS. Give the service account read access to the PEM files and restrict private-key access. The TLS listener requires sign-in and can be used with or without the local dashboard.

In the desktop Connect screen, select **Secure connection** and enter the host, port, account and password. You can also launch a prefilled connection. For a certificate issued by a private CA, add `--ca /path/to/ca.pem` or set `OPENNOTE_CA_FILE` to that file.

```sh
./OpenNoteClient --tls notes.example.org 5432
```

Board owners can issue and revoke single-use viewer or editor invites under **Board access**, and can change or remove members by account name. Share the server address and invitation code with an account the host has created. The recipient signs in and redeems the code from the board picker.

### Browser access

Install `python3-aiohttp` on the gateway host. Copy the bundled example and set the HTTPS origin, PEM paths, and native backend address. Use the hostname expected by the backend certificate as `backend.server_name`. Set `backend.ca_file` for a private backend CA. The browser must also trust the gateway certificate. To handle browser clients on another device, set an address they can reach and set `origin` to the exact external HTTPS origin including any nondefault port. Keep the dashboard on its separate loopback listener. [Gateway example](../../web/example.json)

```sh
sudo apt install python3-aiohttp
cp web/example.json gateway.json
# Edit gateway.json before starting it.
python3 web/gateway.py --config gateway.json
```

Open the configured HTTPS origin, sign in, and choose a board or redeem an invite. To open a board directly, share its `/board/<id>` link. You can append `#invite=<code>` for a signed-in recipient to redeem on opening. The browser shows existing cards and supported attachments, supports live card text edits for owners and editors, and retains unsent text while the page stays open. Use the desktop client to create boards and cards, arrange the canvas, or manage board access.

## Install as an unprivileged service

On a Linux host running systemd, create a dedicated `opennote` user and group. Put the extracted application under `/opt/opennote`, copy the example configuration to `/etc/opennote/server.json`, and install `opennote.service` in `/etc/systemd/system`. Give the service user access to the configuration and keep the application files owned by the operator or package manager. The unit creates its persistent state directory at `/var/lib/opennote`.

Start the service with `sudo systemctl enable --now opennote`. Use `sudo systemctl stop opennote` for a graceful shutdown and `sudo journalctl -u opennote` to read the service logs. The example sends logs to the journal, which can manage retention.

For an upgrade, take a backup and stop the old server before starting the new one with the same database path. To move from a source checkout, stop the source server and install a snapshot of its `opennote.db` as `/var/lib/opennote/opennote.db`, owned by the service account.

## Back up and restore

Run the backup command as the server user with the same configuration. A backup uses the SQLite Online Backup API and checks the result before putting it at the requested path. Choose an unused destination in a directory writable by the service user. The command can run while clients are connected.

```sh
sudo install -d -m 0700 -o opennote -g opennote /var/lib/opennote/backups
sudo -u opennote /opt/opennote/OpenNoteServer --config /etc/opennote/server.json \
  --backup /var/lib/opennote/backups/opennote-backup.db
```

Test restore by creating a separate instance with its own unused port and fresh state directory. With that restore instance stopped, copy the backup into the `database_path` specified by its configuration. Give the restore service user ownership and write access before starting it. Connect to the restore instance and check board IDs, text, and attachments. Keep the live database and the original backup available while validating the restore.

## Local release checks

From the source checkout, run `python3 tests/protocol_runner.py` for the protocol suite and `python3 tests/release_smoke.py --server PATH_TO_OPENNOTESERVER` against the packaged server. Run `python3 tests/access_smoke.py` for TLS, board roles, migrations, and the local status API. Run `python3 tests/browser_smoke.py` with `python3-aiohttp` installed to exercise browser sessions and collaboration. Run `make build/discovery-smoke` and `build/discovery-smoke` for the DNS-SD record fixture.
