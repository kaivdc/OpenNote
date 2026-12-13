# OpenNote
OpenNote is a self-hostable virtual whiteboarding application consisting of a self-hostable server executable, and a client executable, capable of accessing any server and navigating its list of boards. These boards update as the client creates changes, exercising server-side authority and saving/loading form a database.
[Github Repo](https://github.com/kaivdc/OpenNote/)


## Team Members
Kairos VanDeCar
Derek Colie

## Features
- Create, join, refresh, and delete boards from the board selection screen
- View a board's name, ID, creation date, and most recent edit date
- Create, move, resize, edit, and delete cards
- Drop a local image file onto a card to share it with other participants
- Create and edit connectors between cards
- Change the board theme and save a board with its current name or a new name
- Select and delete multiple cards and connectors
- Show other clients' selected objects with their chosen names and highlight colors
- Change the client's display name and selection highlight color in board settings
- Share board changes with clients connected to the same board (P3)
- Save board data in a SQLite database
- Run a local server dashboard and advertise a server through opt-in LAN discovery
- Share boards over TLS with accounts, invitations, and viewer, editor, and owner roles
- Open an existing board and collaborate on card text from a browser

## Repository layout
-  `client/` contains the desktop client, rendering, local command handling, and packet creation code.
-  `server/` contains the server, board command handling, database, and logging code.
-  `shared/` contains board and settings types used by both applications.
-  `web/` contains the optional HTTPS browser client and gateway.
-  `imgui/`, `third_party/`, and `resources/` contain GUI, image-decoding, and icon resources.
- The Makefile, run and dependency scripts, and this README stay in the project root.

## Requirements
The Linux build uses C++20, GNU Make, and a C++ compiler. The following Linux instructions also work in WSL with a graphical display such as WSLg.

On Ubuntu or WSL, run this from the project directory to install the build tools and system libraries:
```sh
./install-dependencies.sh
```
The project includes Dear ImGui source files under `imgui/` and `stb_image.h` under `third_party/`. The JSON library, GLFW, OpenGL, SQLite, and OpenSSL are system dependencies.

The Makefile also has a macOS build path. That path requires a C++20 compiler, Make, GLFW, OpenSSL, SQLite, and nlohmann/json to be installed.

## Build on Windows

Use a checkout on the Windows filesystem and run these commands in an MSYS2 UCRT64 shell.

```sh
pacman -S --needed mingw-w64-ucrt-x86_64-{gcc,cmake,ninja,glfw,nlohmann-json,sqlite3,openssl}
cmake -S . -B build/windows -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$(cygpath -m /ucrt64)"
cmake --build build/windows
```

The build produces `OpenNoteServer.exe` and `OpenNoteClient.exe` in `build/windows`. Run the server from a terminal and connect from the desktop client. The client needs an OpenGL 3.3 driver.

To create the portable Windows download, run `bash packaging/windows/package.sh build/windows` from the same shell. Extract `opennote-windows-x64.zip` into a folder, then run `Start-OpenNote-Server.cmd` and open `OpenNoteClient.exe`. The archive includes the application DLLs, so the extracted app runs on Windows x64 without MSYS2. [Windows releases](https://github.com/kaivdc/OpenNote/releases)

## Build
From the project directory, run:
```sh
make
```
This builds `OpenNoteServer` and `OpenNoteClient`. To remove generated executables and object files, run:
```sh
make  clean
```

## Run the client and server together
To build and start a local server and client together (easy test, connecting at <port> on <ip>), run:
```sh
./run.sh <port>
```
`run.sh` cleans and rebuilds the executables and object files each time. It starts the server, connects the client to `127.0.0.1`, and stops the server when the client window closes. It does not remove the database or server log.

## Run the client and server separately
Start the server in one terminal with <port>:
```sh
./OpenNoteServer <port> [listen_address]
```
Launch the client to enter a hostname or IP address and port. The Connect screen remembers successful endpoints and lets you retry or switch servers.

```sh
./OpenNoteClient
```

Pass a host and optional port to connect automatically. The default port is 5432.

```sh
./OpenNoteClient localhost 5432
```

The server defaults to the loopback address `127.0.0.1`. For a trusted LAN, explicitly enable LAN mode and supply a bind address. Use the server's reachable LAN address or hostname in the client. Board sessions use plaintext TCP with anonymous access, so restrict the listener to a trusted network.

```sh
./OpenNoteServer --trusted-lan 5432 0.0.0.0
```

To enable discovery, set `discovery.display_name` in the server configuration and bind the board listener to the LAN. Select **Nearby servers** on the desktop Connect screen. Windows uses the system DNS-SD provider and Linux uses Avahi. Both share the same OpenNote service type. Manual host and port entry remains available.

For authenticated access, configure a TLS listener and provision accounts on the server. On the Connect screen, select **Secure connection** and enter your account and password. The packaged guide covers TLS, local discovery, and browser links. [Set up secure access](packaging/linux/README.md#authenticated-board-access)

## Linux package and server configuration

Run `make package-linux` from a Linux or Ubuntu/WSL build environment. It bundles both binaries, client assets, the optional browser gateway, a systemd unit, and third-party notices in `build/opennote-linux-<arch>.tar.gz`. The native package targets the build distribution and architecture with the corresponding system libraries. A desktop install needs a graphical display such as WSLg. [Linux packaging and configuration](packaging/linux/README.md)

## Using OpenNote
1. Start the server and open one or more clients.
2. Use **Create Board** to make a board, or **Refresh Board List** and **Join Board** to open a saved board.
3. Use the board context menu to create a card, change the theme, or save the board. Use **Save Board As** to give it a different name.
4. Create connectors between cards, edit cards, and drag or resize objects. Other clients on that board receive accepted changes from the server.
5. Close a client normally to disconnect. Boards are saved when changes are accepted, when the last client leaves a board, and during server shutdown.

## Client/server protocol
The client and server communicate over TCP, with TLS in authenticated mode. A packet consists of a 5-byte header followed by a JSON payload.

| Header part | Size | Meaning |
| --- | ---: | --- |
| Opcode | 1 byte | Message type |
| Payload length | 4 bytes | Unsigned byte count in network byte order |
| Payload | Variable | JSON text payload |

The payload limit is 10 MiB. Complete board snapshots must also fit within this limit. The server accepts up to 16 client connections at a time. It closes clients that leave a packet incomplete for 60 seconds, stay idle for 90 seconds, take over 10 seconds to receive a packet, or fill their 10 MiB outgoing queue. The client sends a heartbeat every 30 seconds to keep an idle session open. The receiver reads the header and payload fully, so one TCP read is not treated as one complete packet. Several packets may arrive in one stream.

Every board snapshot includes a board ID and revision. Accepted board updates include the same values. Clients ignore updates for another board or an older revision. If a client detects a missing revision, it requests a fresh snapshot.

| Opcode | Name | Purpose |
| --- | --- | --- |
| `0x00` | `HEARTBEAT` | Client heartbeat |
| `0x02` | `MOVE_CARD` | Change card position, size, or draw order |
| `0x03` | `EDIT_CARD_CONTENT` | Change card text, embedded image, or color |
| `0x04` | `CREATE_CARD` | Create a card; server assigns its ID |
| `0x05` | `DELETE_CARD` | Delete a card and its attached connectors |
| `0x06` | `CREATE_CONNECTOR` | Connect two cards |
| `0x07` | `EDIT_CONNECTOR` | Change connector appearance |
| `0x08` | `DELETE_CONNECTOR` | Delete a connector |
| `0x09` | `SYNC_BOARD` | Join a board and receive its current state and revision |
| `0x0A` | `CLIENT_CONNECTED` | Notify board clients that a client joined |
| `0x0B` | `CLIENT_DISCONNECTED` | Notify board clients that a client left |
| `0x10` | `DISCONNECT` | End the client session |
| `0x11` | `EDIT_BOARD_THEME` | Change a board theme color |
| `0x12` | `DELETE_OBJECTS` | Delete selected cards and connectors |
| `0x13` | `BRING_CARD_TO_FRONT` | Raise a card in draw order |
| `0x14` | `SAVE_BOARD` | Save the current board, optionally with a new name |
| `0x15` | `BOARD_SAVED` | Confirm a successful board save |
| `0x16` | `LIST_BOARDS` | Request the available board list |
| `0x17` | `BOARD_LIST` | Return board names, IDs, dates, and themes |
| `0x18` | `CREATE_BOARD` | Create and join a board |
| `0x19` | `DELETE_BOARD` | Delete a saved board with no connected clients |
| `0x20` | `OBJECT_SELECTION` | Share a client's selected object and highlight color |
| `0x30` | `HELLO` | Negotiate access protocol version 1 after TLS |
| `0x31` | `LOGIN` | Authenticate with an account password or resume token |
| `0x32` | `ISSUE_INVITE` | Issue a single-use board invitation |
| `0x33` | `REDEEM_INVITE` | Redeem an invitation from a signed-in session |
| `0x34` | `REVOKE_INVITE` | Revoke an outstanding board invitation |
| `0x35` | `SET_BOARD_MEMBER` | Change or remove a board membership |
| `0xFF` | `ERROR` | Return an error code and message |
Examples of JSON payloads:
```json
{"x":100,"y":120,"text":"Example card"}
```
This is a `CREATE_CARD` request. The server returns the created card with its assigned `cardID` and full state. Card positions `x` and `y` are the card center coordinates. The `mediaURL` field accepts an encoded image data URL or an empty string to clear an attachment.
```json
{"boardID":1}
```
This is a `SYNC_BOARD` request. The server responds with a board snapshot containing the board name and dates, theme, cards, connectors, and next object IDs.
```json
{"cardID":3,"text":"Updated text","expectedTextRevision":4}
```
This is a card text update. The server accepts it only when `expectedTextRevision` matches the current card text version. If another client changed the text first, the server returns an `ERROR` with the latest text and revision so the client can keep the draft and ask the user how to continue.
```json
{"objectType":"card","objectID":3,"selected":true,"clientName":"Kairo","selectionColor":{"r":255,"g":128,"b":64,"a":255}}
```
This is an `OBJECT_SELECTION` request. Set `selected` to `false` when the client deselects the object. The server adds the client socket and board ID to the event it sends to the other clients on the board. Selection information is temporary and is not saved with the board.
```json
{"errCode":404,"errorMsg":"Card ID not found on this board."}
```
This is an `ERROR` payload. The opcode is `0xFF`. error codes and messages explain why a request failed.

## Data and logs
- Without a configuration file, the server creates or opens `opennote.db` and appends timestamped logs to `opennote.log` in its working directory. The SQLite database stores saved boards, cards, connectors, themes, names, and dates.
- Use `--config FILE` to choose the listener, share address, database location, status file, and log path. Set `log_path` to `null` to use console output. The packaged service uses a persistent state directory and the service journal. [Configuration and recovery](packaging/linux/README.md)
- The log records server startup and listening port, client connections and disconnections, requests, outcomes, and errors. It should not be used to record passwords or other secrets.

## Testing

Build the CMake test targets and run `opennote-lan-connect-smoke "Server display name"` on a client on the same network as your test server. It finds the advertised server and requests its board list using the desktop connector. Pass `--withdrawal` to also check that the server disappears when it stops. For a TLS test server, supply a CA file if needed and set `OPENNOTE_SMOKE_ACCOUNT` and `OPENNOTE_SMOKE_PASSWORD` for the fixture account.

Build with `make`, then start the server and client using the commands above. Test board selection and saving, card and connector operations, image file attachments, and restoring a board after a server restart. Most test cases can be easily conducted through the use of the context menu (right click on background, card, or connector), or keyboard shortcuts.

Run the protocol test script after building with `python3 tests/protocol_runner.py`. It starts the server with a fresh database in a separate temporary folder. It saves test results, server console output, and the timestamped server log in that folder. Test results are produced by the script and are separate from server output. Use `--server`, `--port`, or `--output-dir` to set the server program, port, or output folder.

### Context Menu Options
| Where you right-click | Option | What it does |
|---|---|---|
| Empty board space | Create Card | Creates a card at the cursor |
| Empty board space | Edit theme... | Opens the theme editor |
| Empty board space | Save Board | Saves the current board |
| Empty board space | Save Board As... | Saves the board under a name you enter |
| Card | Connect to... | Starts connector mode; click another card to connect it |
| Card | Delete Card | Deletes that card |
| Connector | Delete Connector | Deletes that connector |
| Multiple selected objects | Delete Selected | Deletes the selected cards and connectors |

### Keybinds
| Key | What it does | When it applies |
|---|---|---|
| Delete | Deletes the selected cards and connectors | When a text field is not focused |
| Escape | Exits connector mode | While drawing a connector |
| Enter or keypad Enter | Confirms the selected color | In the color picker, when a text field is not focused |
| Enter | Saves the board name | While entering a name in “Save Board As...” |

## Current limitations

- The desktop client needs a working GLFW/OpenGL display.
- The optional browser client supports opening boards and editing text on existing cards.
- Shared images are embedded when a user drops a file onto a card. Files are limited to 6 MiB and 64 × 1024 × 1024 pixels and count toward the board snapshot limit. Saved URL or path attachments display a placeholder until replaced with a local file.
- Each card supports up to 4096 bytes of text.
- A complete board snapshot and each packet can be up to 10 MiB. A change that would make a board exceed the snapshot limit is rejected.
- The server accepts up to 16 client connections at a time.
- The server listens on `127.0.0.1` by default. For network access, configure an explicit listen address and choose authenticated TLS or the trusted-LAN mode.

## Third-party Dependencies

- [Dear ImGui](https://github.com/ocornut/imgui) provides the GUI source in `imgui/`.
- [stb_image](https://github.com/nothings/stb) provides image decoding through `third_party/stb_image.h`.
- GLFW, OpenGL, SQLite, OpenSSL, and nlohmann/json are external build dependencies installed on the system.
