// Entry point of the Digital Twin Server. The start-up sequence is in Server/ServerApp.cpp (port of DTServerRust/src/main.rs).

#include "Server/ServerApp.h"

int main(int Argc, char **Argv)
{
    return DigitalTwin::Server::runServer(Argc, Argv);
}
