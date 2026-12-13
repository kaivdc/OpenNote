OpenNote for Windows x64

Extract the entire ZIP before starting either application. Keep the DLLs and
resources with the executables. The desktop app requires an OpenGL 3.3 driver.

Run Start-OpenNote-Server.cmd to host a board on this computer. The server
listens on 127.0.0.1:5432 by default. Its database and logs are stored under
%LOCALAPPDATA%\OpenNote\server. Stop it with Ctrl+C in its console.

Open OpenNoteClient.exe and enter the host and port. For a server on this
computer, enter 127.0.0.1 and 5432. Client settings live in
%LOCALAPPDATA%\OpenNote.

Select Nearby servers to find Windows and Linux hosts that advertise OpenNote
on your local network. Hosting an advertised server requires a LAN bind and
a discovery.display_name in the server configuration. Use a secure connection
for remote access and for networks outside your trust.

For a custom configuration, run OpenNoteServer.exe --config FILE from a
terminal. The project repository documents TLS, trusted LAN mode, and backups.

https://github.com/kaivdc/OpenNote
