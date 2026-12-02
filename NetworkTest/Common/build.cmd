@echo off
setlocal
pushd "%~dp0"
if not exist build mkdir build
cl /nologo /EHsc /W4 /std:c++14 ..\Server\server.cpp Packet.cpp SocketUtils.cpp MapItemSync.cpp ..\..\CrazyArcade\Board.cpp ..\..\CrazyArcade\IceState.cpp /Fe:build\Server.exe /Fo:build\ /link Ws2_32.lib
if not "%errorlevel%"=="0" goto failed
cl /nologo /EHsc /W4 /std:c++14 ..\Client\client.cpp Packet.cpp SocketUtils.cpp MapItemSync.cpp /Fe:build\Client.exe /Fo:build\ /link Ws2_32.lib
if not "%errorlevel%"=="0" goto failed
cl /nologo /EHsc /W4 /std:c++14 Packet.cpp PacketTests.cpp /Fe:build\PacketTests.exe /Fo:build\ /link Ws2_32.lib
if not "%errorlevel%"=="0" goto failed
build\PacketTests.exe
if not "%errorlevel%"=="0" goto failed
cl /nologo /EHsc /W4 /std:c++14 BombTests.cpp MapItemSync.cpp ..\..\CrazyArcade\Board.cpp ..\..\CrazyArcade\IceState.cpp /Fe:build\BombTests.exe /Fo:build\ /link Ws2_32.lib
if not "%errorlevel%"=="0" goto failed
build\BombTests.exe
if not "%errorlevel%"=="0" goto failed
cl /nologo /EHsc /W4 /std:c++14 ReceiveQueueTests.cpp Packet.cpp SocketUtils.cpp MapItemSync.cpp ..\..\CrazyArcade\Board.cpp ..\..\CrazyArcade\IceState.cpp /Fe:build\ReceiveQueueTests.exe /Fo:build\ /link Ws2_32.lib
if not "%errorlevel%"=="0" goto failed
build\ReceiveQueueTests.exe
if not "%errorlevel%"=="0" goto failed
cl /nologo /EHsc /W4 /std:c++14 BroadcastTests.cpp Packet.cpp MapItemSync.cpp ..\..\CrazyArcade\Board.cpp ..\..\CrazyArcade\IceState.cpp /Fe:build\BroadcastTests.exe /Fo:build\ /link Ws2_32.lib
if not "%errorlevel%"=="0" goto failed
build\BroadcastTests.exe
if not "%errorlevel%"=="0" goto failed
cl /nologo /EHsc /W4 /std:c++14 ForestPickupTests.cpp Packet.cpp MapItemSync.cpp ..\..\CrazyArcade\Board.cpp ..\..\CrazyArcade\IceState.cpp /Fe:build\ForestPickupTests.exe /Fo:build\ /link Ws2_32.lib
if not "%errorlevel%"=="0" goto failed
build\ForestPickupTests.exe
if not "%errorlevel%"=="0" goto failed
popd
exit /b 0
:failed
popd
exit /b 1
