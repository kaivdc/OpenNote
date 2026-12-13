CXX ?= g++

# Detect the host OS
UNAME_S := $(shell uname -s)

# Common compile flags
CXXFLAGS = -g -std=c++20 -pthread -Wall -Wextra -Iclient -Iserver -Ishared -Iimgui -Iimgui/backends -Ithird_party

# Base link flags, extended per-platform below
SERVER_LDFLAGS = -pthread
CLIENT_LDFLAGS = -pthread

SERVER_LDFLAGS += -lsqlite3

ifeq ($(UNAME_S),Darwin)
    # Homebrew prefix differs between Intel (/usr/local) and Apple Silicon (/opt/homebrew)
    BREW_PREFIX := $(shell brew --prefix 2>/dev/null)
    ifneq ($(BREW_PREFIX),)
        CXXFLAGS       += -I$(BREW_PREFIX)/include -I$(BREW_PREFIX)/opt/openssl@3/include -I$(BREW_PREFIX)/opt/nlohmann-json/include
        SERVER_LDFLAGS += -L$(BREW_PREFIX)/opt/openssl@3/lib -lssl -lcrypto
        CLIENT_LDFLAGS += -L$(BREW_PREFIX)/lib -L$(BREW_PREFIX)/opt/openssl@3/lib -lssl -lcrypto
    endif
    # OpenGL is deprecated
    CXXFLAGS       += -DGL_SILENCE_DEPRECATION
    CLIENT_LDFLAGS += -lglfw -framework OpenGL -framework Cocoa -framework IOKit -framework CoreVideo
else ifeq ($(UNAME_S),Linux)
    # Linux & WSL
    SERVER_LDFLAGS += -lssl -lcrypto
    CLIENT_LDFLAGS += -lglfw -lGL -ldl -lssl -lcrypto
# Default to linux make so we can expand if we choose to add windows while keeping linux defined above
else
    SERVER_LDFLAGS += -lssl -lcrypto
    CLIENT_LDFLAGS += -lglfw -lGL -ldl -lssl -lcrypto
endif

# ImGui source files
IMGUI_SRCS = imgui/imgui.cpp imgui/imgui_draw.cpp imgui/imgui_tables.cpp imgui/imgui_widgets.cpp \
             imgui/backends/imgui_impl_glfw.cpp imgui/backends/imgui_impl_opengl3.cpp
IMGUI_OBJS = $(IMGUI_SRCS:.cpp=.o)
SHARED_OBJS = shared/CardImage.o shared/PacketTransport.o shared/LanDiscovery.o shared/LanDiscoveryPosix.o shared/Socket.o

SERVER_OBJS = server/OpenNoteServer.o server/ServerBoardCommandProcessor.o server/BoardDatabase.o \
              server/ServerLogging.o server/ServerConfig.o server/ServerBackup.o server/AdminServer.o \
              server/AccessStore.o server/ServerAccess.o
CLIENT_OBJS = client/OpenNoteClient.o client/ClientConnection.o client/ClientRenderer.o client/BoardInspector.o client/ClientImageCache.o \
              client/LocalBoardCommandHandler.o client/PacketCreation.o

all: OpenNoteServer OpenNoteClient

.PHONY: all clean package-linux

package-linux: all
	bash packaging/linux/package.sh

build/discovery-smoke: tests/discovery_smoke.cpp shared/LanDiscovery.o shared/LanDiscoveryPosix.o
	mkdir -p build
	$(CXX) $(CXXFLAGS) -o $@ $^

# Build the Server exe
OpenNoteServer: $(SERVER_OBJS) $(SHARED_OBJS)
	$(CXX) $(CXXFLAGS) -o OpenNoteServer $(SERVER_OBJS) $(SHARED_OBJS) $(SERVER_LDFLAGS)

# Build the client exe (client, renderer, and ImGui)
OpenNoteClient: $(CLIENT_OBJS) $(IMGUI_OBJS) $(SHARED_OBJS)
	$(CXX) $(CXXFLAGS) -o OpenNoteClient $(CLIENT_OBJS) $(IMGUI_OBJS) $(SHARED_OBJS) $(CLIENT_LDFLAGS)

$(CLIENT_OBJS): shared/BoardStructs.h shared/ClientSettings.h client/BoardCommands.h client/BoardUIState.h \
                client/BoardInspector.h client/ClientImageCache.h client/ClientRenderer.h client/ColorPicker.h \
                client/LocalBoardCommandHandler.h client/PacketCreation.h client/ClientConnection.h
$(SERVER_OBJS): shared/BoardStructs.h shared/ClientSettings.h server/ServerBoardCommandProcessor.h \
                server/BoardDatabase.h server/ServerLogging.h server/ServerConfig.h server/ServerBackup.h
$(CLIENT_OBJS) $(SERVER_OBJS): shared/AtomicFile.h shared/ServerEndpoint.h shared/CardImage.h
$(CLIENT_OBJS) $(SERVER_OBJS): shared/PlatformPaths.h
$(CLIENT_OBJS) $(SERVER_OBJS) shared/PacketTransport.o: shared/PacketTransport.h shared/AccessProtocol.h
$(CLIENT_OBJS) $(SERVER_OBJS) shared/PacketTransport.o shared/Socket.o: shared/Socket.h
client/OpenNoteClient.o client/ClientRenderer.o server/OpenNoteServer.o shared/LanDiscovery.o shared/LanDiscoveryPosix.o: shared/LanDiscovery.h
shared/LanDiscovery.o: shared/Socket.h
shared/LanDiscovery.o shared/LanDiscoveryPosix.o: shared/AccessProtocol.h
server/OpenNoteServer.o server/AccessStore.o server/ServerAccess.o: server/AccessStore.h server/ServerAccess.h
server/OpenNoteServer.o: server/AdminServer.h
server/AdminServer.o: server/AdminServer.h server/AdminAssets.h
shared/CardImage.o: shared/CardImage.h third_party/stb_image.h

client/%.o: client/%.cpp
	$(CXX) $(CXXFLAGS) -c $< -o $@

server/%.o: server/%.cpp
	$(CXX) $(CXXFLAGS) -c $< -o $@

shared/%.o: shared/%.cpp
	$(CXX) $(CXXFLAGS) -c $< -o $@

# imgui core
imgui/%.o: imgui/%.cpp
	$(CXX) $(CXXFLAGS) -c $< -o $@

imgui/backends/%.o: imgui/backends/%.cpp
	$(CXX) $(CXXFLAGS) -c $< -o $@

 # clean
clean:
	rm -f OpenNoteServer OpenNoteClient *.o client/*.o server/*.o shared/*.o imgui/*.o imgui/backends/*.o core
