#include"pch.h"
#include "BoardRender.h"
#include "IceState.h"
#include"Train.h"
#include"Bomb.h"
#include"ResourceManager.h"
#include "OnlineConnection.h"
#include "../NetworkTest/Common/MapItemSync.h"
#include "../NetworkTest/Common/PlayerMovement.h"
#include "../NetworkTest/Common/BombSync.h"
#include "../NetworkTest/Common/FullState.h"
#include <memory>
#include <sstream>
#include <mmsystem.h>
#pragma comment(lib, "winmm.lib")
#include <shlwapi.h>  // PathFileExists를 사용하기 위해 추가

#pragma comment(lib, "shlwapi.lib")  // shlwapi 라이브러리 링크
HINSTANCE g_hInst;
LPCTSTR lpszClass = L"Window Class Name";
LPCTSTR lpszWindowName = L"CrazyArcade";
// Windows input stays local; movement code consumes only the selected direction.
static int GetMovementDirection(const bool* keys, int upKey, int downKey, int leftKey, int rightKey) {
    if (keys[upKey]) return DIR_UP;
    if (keys[downKey]) return DIR_DOWN;
    if (keys[leftKey]) return DIR_LEFT;
    if (keys[rightKey]) return DIR_RIGHT;
    return DIR_NONE;
}

static bool IsWasdKey(WPARAM key) {
    return key == 'W' || key == 'S' || key == 'A' || key == 'D';
}

static bool IsMovementKey(WPARAM key) {
    return IsWasdKey(key) || key == VK_UP || key == VK_DOWN || key == VK_LEFT || key == VK_RIGHT;
}

static std::unique_ptr<OnlineConnection> onlineConnection;

static INT_PTR CALLBACK OnlineConnectDialog(HWND dialog, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_INITDIALOG: {
        const auto address = reinterpret_cast<const std::string*>(lParam);
        SetWindowLongPtr(dialog, DWLP_USER, lParam);
        SetDlgItemTextA(dialog, IDC_SERVER_ADDRESS, address->c_str());
        SendDlgItemMessage(dialog, IDC_SERVER_ADDRESS, EM_SETLIMITTEXT, 63, 0);
        return TRUE;
    }
    case WM_COMMAND:
        if (LOWORD(wParam) == IDOK) {
            char text[64]{};
            GetDlgItemTextA(dialog, IDC_SERVER_ADDRESS, text, sizeof(text));
            const std::string address(text);
            constexpr char whitespace[] = " \t\r\n";
            const auto first = address.find_first_not_of(whitespace);
            if (first == std::string::npos) {
                MessageBox(dialog, L"서버 IPv4 주소를 입력하세요.", L"온라인 접속", MB_OK | MB_ICONINFORMATION);
                SetFocus(GetDlgItem(dialog, IDC_SERVER_ADDRESS));
                return TRUE;
            }
            auto savedAddress = reinterpret_cast<std::string*>(GetWindowLongPtr(dialog, DWLP_USER));
            const auto last = address.find_last_not_of(whitespace);
            *savedAddress = address.substr(first, last - first + 1);
            EndDialog(dialog, IDOK);
            return TRUE;
        }
        if (LOWORD(wParam) == IDCANCEL) {
            EndDialog(dialog, IDCANCEL);
            return TRUE;
        }
        break;
    }
    return FALSE;
}

static SIZE StartScreenSize(HWND window) {
    RECT client{};
    GetClientRect(window, &client);
    return {(std::min)(client.right, 1500L), (std::min)(client.bottom, 900L)};
}

static const wchar_t* PeerLeaveText(network::LeaveReason reason) {
    switch (reason) {
    case network::LeaveReason::Closed: return L"상대방 연결 종료";
    case network::LeaveReason::TransportError: return L"상대방 연결 오류";
    case network::LeaveReason::Timeout: return L"상대방 응답 시간 초과";
    case network::LeaveReason::ProtocolError: return L"상대방 프로토콜 오류";
    }
    return L"상대방 연결 종료";
}

constexpr UINT_PTR kOnlineTimer = 3;
constexpr ULONGLONG kManualResyncSpacingMs = 1100;
constexpr ULONGLONG kManualResyncTimeoutMs = 4500;
constexpr ULONGLONG kResyncNoticeMs = 2200;
constexpr unsigned kManualResyncAttempts = 2;

enum class ManualResyncNotice { Hidden, Pending, Applied, TimedOut };
constexpr ULONGLONG kOnlineWalkPreviewMs = 100;

static bool CanPreviewOnlineWalk(const Player& player, int direction,
                                 const Board board[MAP_TILES][MAP_TILES]) {
    if (direction == DIR_NONE || player.IsMoving()) return false;
    const int x = player.GetX() + (direction == DIR_RIGHT) - (direction == DIR_LEFT);
    const int y = player.GetY() + (direction == DIR_DOWN) - (direction == DIR_UP);
    return CanMoveTo(x, y, board);
}

static int FirstOnlineWalkCount(const Player& player) {
    return (player.GetMoveCount() / 4 + 1) % 4 * 4;
}

static std::uint8_t MovementMask(int dir) {
    switch (dir) {
    case DIR_UP: return network::kInputUp;
    case DIR_DOWN: return network::kInputDown;
    case DIR_LEFT: return network::kInputLeft;
    case DIR_RIGHT: return network::kInputRight;
    default: return network::kInputNone;
    }
}

static void ApplyOnlineAbilities(Player& player, const ItemAbilities& abilities) {
    player.SetSpeed(abilities.speed);
    player.SetBomb_distance(abilities.blastRange);
    player.SetMaxBomb(abilities.bombLimit);
}

static void InitOnlinePlayer(Player& player, int id, int stage, int color, const ItemAbilities& abilities) {
    const auto start = PlayerStartCell(stage, id);
    player.Init_Player({start.x, start.y});
    player.SetPlayerNum(id);
    player.SetColor(color);
    ApplyOnlineAbilities(player, abilities);
    if (HBITMAP original = LoadBitmap(g_hInst, MAKEINTRESOURCE(IDB_BITMAP_PLAYER))) {
        HBITMAP sprite = color ? AdjustBitmapHueWithFilter(original, color, 0, 20) : nullptr;
        if (sprite) DeleteObject(original);
        ResourceManager::SetBitmap(id == 1 ? BitmapID::Player1Moving : BitmapID::Player2Moving,
                                   sprite ? sprite : original);
    }
}

static void ApplyOnlinePosition(Player& player, const network::PlayerPosition& p) {
    const float progress = p.progress / static_cast<float>(network::kCellUnits);
    const float px = p.cell.x + (p.target.x - p.cell.x) * progress;
    const float py = p.cell.y + (p.target.y - p.cell.y) * progress;
    if (px != player.GetPx() || py != player.GetPy())
        player.SetMoveCount((player.GetMoveCount() + 1) % 16);
    player.SetX(p.cell.x);
    player.SetY(p.cell.y);
    player.SetDestX(p.target.x);
    player.SetDestY(p.target.y);
    player.SetPx(px);
    player.SetPy(py);
    int direction = DIR_DOWN;
    if (p.facing == network::kInputUp) direction = DIR_UP;
    if (p.facing == network::kInputLeft) direction = DIR_LEFT;
    if (p.facing == network::kInputRight) direction = DIR_RIGHT;
    player.SetDir(direction);
}

void DrawOutlinedText(HDC hdc, int x, int y, const wchar_t* text, bool centered = false) {
    // 폰트 생성 (크고 두꺼운 글씨)
    HFONT hFont = CreateFont(
        48, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
        L"맑은 고딕"
    );

    HFONT oldFont = (HFONT)SelectObject(hdc, hFont);
    const int length = static_cast<int>(wcslen(text));
    if (centered) {
        SIZE extent{};
        if (GetTextExtentPoint32(hdc, text, length, &extent))
            x -= extent.cx / 2;
    }

    // 배경 투명하게 설정
    SetBkMode(hdc, TRANSPARENT);

    // 외곽선(Stroke)을 위한 경로 시작
    BeginPath(hdc);
    TextOut(hdc, x, y, text, length);
    EndPath(hdc);

    // 외곽선 색
    HPEN hPen = CreatePen(PS_SOLID, 2, RGB(0, 0, 0));
    HPEN oldPen = (HPEN)SelectObject(hdc, hPen);

    // 안쪽 채우기 색
    HBRUSH hBrush = CreateSolidBrush(RGB(255, 165, 0));
    HBRUSH oldBrush = (HBRUSH)SelectObject(hdc, hBrush);

    StrokeAndFillPath(hdc);

    // 정리
    SelectObject(hdc, oldBrush);
    DeleteObject(hBrush);
    SelectObject(hdc, oldPen);
    DeleteObject(hPen);
    SelectObject(hdc, oldFont);
    DeleteObject(hFont);
}

static int frameCount = 0;
static DWORD lastTime = GetTickCount();  // 시작 시간(ms)
static int currentFPS = 0;
LRESULT CALLBACK WndProc(HWND hWnd, UINT iMessage, WPARAM wParam, LPARAM lParam);
int WINAPI WinMain(_In_ HINSTANCE hInstance, _In_opt_ HINSTANCE hPrevInstance, _In_ LPSTR lpszCmdParam, _In_ int nCmdShow) {
    std::istringstream args(lpszCmdParam);
    std::string mode, ip, extra;
    if (args >> mode) {
        ip = "127.0.0.1";
        if (mode != "--online" || ((args >> ip) && (args >> extra))) {
            MessageBox(nullptr, L"Usage: CrazyArcade.exe [--online [server IPv4]]", L"CrazyArcade", MB_OK);
            return 1;
        }
    }
    HWND hWnd;
    MSG Message;
    WNDCLASSEX WndClass;
  

   

    g_hInst = hInstance;
    ResourceManager::LoadAll(g_hInst);
  
    WndClass.cbSize = sizeof(WndClass);
    WndClass.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    WndClass.lpfnWndProc = (WNDPROC)WndProc;
    WndClass.cbClsExtra = 0;
    WndClass.cbWndExtra = 0;
    WndClass.hInstance = hInstance;
    WndClass.hIcon = LoadIcon(NULL, IDI_APPLICATION);
    WndClass.hCursor = LoadCursor(NULL, IDC_ARROW);
    WndClass.hbrBackground = (HBRUSH)GetStockObject(WHITE_BRUSH);
    WndClass.lpszMenuName = NULL;
    WndClass.lpszClassName = lpszClass;
    WndClass.hIconSm = LoadIcon(NULL, IDI_APPLICATION);
    //위의 12개의 항목을 다 만들어야 윈도우가 생길거임.
    RegisterClassEx(&WndClass);//만든 윈도우를 레지스터에 등록?하는거라함

    hWnd = CreateWindow(lpszClass, lpszWindowName, WS_OVERLAPPEDWINDOW | WS_HSCROLL | WS_VSCROLL | WS_CLIPCHILDREN | CS_DBLCLKS,
        0, 0, 1500, 900, NULL, (HMENU)NULL, hInstance, &ip);
    ShowWindow(hWnd, nCmdShow);
    UpdateWindow(hWnd);
    
   
    while (GetMessage(&Message, 0, 0, 0)) {
        TranslateMessage(&Message);
        DispatchMessage(&Message);
    }
    onlineConnection.reset();
    ResourceManager::UnloadAll();
    return Message.wParam;
  

}





LRESULT CALLBACK WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    
    
    PAINTSTRUCT ps;
    HDC hdc;
    static Player p1, p2;
    static bool keyStates[256] = { 0 };
    static Board board[MAP_TILES][MAP_TILES];
    static int selected_stage = 0;
    static std::vector<Bomb> p1bombs;
    static std::vector<Bomb> p2bombs;
	static bool game_started = false;
    static bool game_end = false;
    static int game_winner = 0; 
    static int p1_check_color_pos;
	static int p2_check_color_pos;
	static int p1_hit_cnt = 0;
	static int p2_hit_cnt = 0;
    //스테이지 1
    static int p1Applebox = 0;
    static int p2Applebox = 0;

    //스테이지 2
	static Train train;
    static int p1Time = 0;
	static int p2Time = 0;
	static int p1currentTime = 100;
	static int p2currentTime = 100;
    //스테이지 3
    static IceState ice;
    int& p1CurrentHeart = ice.hearts[0];
    int& p2CurrentHeart = ice.hearts[1];

    //현재 아이템 개수 파악
	static int p1_current_item[3] = { 0,0,0 }; 
	static int p2_current_item[3] = { 0,0,0 }; 

    // Online mode uses this window for input and rendering, without local gameplay timers.
    static HWND onlineButton = nullptr, onlineStatus = nullptr;
    static std::string serverAddress;
    static std::uint8_t onlinePlayerId = 0;
    static std::uint32_t onlineMatchId = 0, previousMatchId = 0, inputSequence = 0, playerTick = 0;
    static bool onlinePlaying = false;
    static bool rematchReady[2]{}, rematchRequested = false;
    static std::uint8_t sentDirection = network::kInputNone;
    static int walkPreviewDirection = DIR_NONE;
    static ULONGLONG walkPreviewUntil = 0;
    static std::vector<std::uint8_t> roomState;
    static int requestedColor = -1; // Input cursor for presses before the server responds.
    static bool peerLeftNotice = false;
    static std::wstring cancelNotice;
    static network::LeaveReason peerLeaveReason = network::LeaveReason::Closed;
    static network::MapItemState onlineMap;
    static network::BombFrame onlineBombFrame;
    static std::uint32_t fullStateSequence = 0;
    static ULONGLONG nextResync = 0, nextManualResync = 0, resyncNoticeUntil = 0;
    static ManualResyncNotice resyncNotice = ManualResyncNotice::Hidden;
    static unsigned manualResyncAttempts = 0;
    static ULONGLONG nextHeartbeat = 0, lastHeartbeatReply = 0;
    static bool recoveryPending = false;
    static bool serverTimedOut = false;
    static std::uint32_t lastCityHit = 0;
    static ULONGLONG cityHitUntil[2]{}, cityHitSoundUntil = 0;

    const auto startOnline = [&] {
        onlineConnection = std::make_unique<OnlineConnection>(serverAddress);
        ShowWindow(onlineButton, SW_HIDE);
        ShowWindow(onlineStatus, SW_HIDE);
        SetFocus(hWnd);
        PlaySound(nullptr, nullptr, 0);
        SetWindowText(hWnd, L"CrazyArcade Online | Connecting...");
        SetTimer(hWnd, kOnlineTimer, network::kMoveTickMs, nullptr);
    };

    if (onlineConnection) {
        using namespace network;
        Player& localPlayer = onlinePlayerId == 2 ? p2 : p1;
        const auto applyOnlinePlayers = [&](const PlayerFrame& frame) {
            const auto& position = frame.players[onlinePlayerId == 2 ? 1 : 0];
            if (walkPreviewDirection != DIR_NONE &&
                (position.progress || position.cell.x != localPlayer.GetX() ||
                 position.cell.y != localPlayer.GetY())) {
                if (position.facing == MovementMask(walkPreviewDirection) && GetTickCount64() < walkPreviewUntil)
                    localPlayer.SetMoveCount((FirstOnlineWalkCount(localPlayer) + 15) % 16);
                walkPreviewDirection = DIR_NONE;
            }
            ApplyOnlinePosition(p1, frame.players[0]);
            ApplyOnlinePosition(p2, frame.players[1]);
        };
        const auto send = [&](PacketType type, std::uint32_t match, std::vector<std::uint8_t> payload) {
            if (onlineConnection->Send(type, match, std::move(payload))) return true;
            onlineConnection->Stop();
            return false;
        };
        const auto requestFullState = [&](ULONGLONG now) {
            if (!send(PacketType::CS_RESYNC, onlineMatchId, ResyncPayload(playerTick))) return false;
            nextManualResync = now + kManualResyncSpacingMs;
            return true;
        };
        const auto clearCityHits = [&] {
            lastCityHit = 0;
            cityHitUntil[0] = cityHitUntil[1] = cityHitSoundUntil = 0;
            p1.SetIsHit(false);
            p2.SetIsHit(false);
        };
        const auto clearOnlineDisplay = [&] {
            p1bombs.clear();
            p2bombs.clear();
            onlineBombFrame = BombFrame{};
            for (auto& row : board)
                for (auto& cell : row) cell = {};
            ice = {};
            p1.SetCurrentApple(0);
            p2.SetCurrentApple(0);
            p1Applebox = p2Applebox = 0;
            p1currentTime = p2currentTime = kCityStartSeconds;
            train = Train{};
            game_end = false;
            game_winner = 0;
            rematchReady[0] = rematchReady[1] = rematchRequested = false;
            inputSequence = playerTick = fullStateSequence = 0;
            nextResync = nextManualResync = resyncNoticeUntil = 0;
            resyncNotice = ManualResyncNotice::Hidden;
            manualResyncAttempts = 0;
            recoveryPending = false;
            sentDirection = kInputNone;
            walkPreviewDirection = DIR_NONE;
            for (bool& key : keyStates) key = false;
            for (int& count : p1_current_item) count = 0;
            for (int& count : p2_current_item) count = 0;
            clearCityHits();
            PlaySound(nullptr, nullptr, 0);
        };
        const auto sendDirection = [&](bool placeBomb = false) {
            if (!onlinePlaying) return;
            const int direction = GetMovementDirection(keyStates, 'W', 'S', 'A', 'D');
            const auto mask = MovementMask(direction);
            if (mask == sentDirection && !placeBomb) return;
            if (inputSequence == (std::numeric_limits<std::uint32_t>::max)()) {
                onlineConnection->Stop();
                return;
            }
            if (send(PacketType::CS_INPUT, onlineMatchId, InputPayload(mask, inputSequence + 1, placeBomb))) {
                ++inputSequence;
                if (mask != sentDirection) {
                    // Show the first step only. Further animation follows authoritative movement.
                    const int preview = selected_stage && CanPreviewOnlineWalk(localPlayer, direction, board)
                        ? direction : DIR_NONE;
                    if (walkPreviewDirection != DIR_NONE || preview != DIR_NONE)
                        InvalidateRect(hWnd, nullptr, FALSE);
                    walkPreviewDirection = preview;
                    walkPreviewUntil = GetTickCount64() + kOnlineWalkPreviewMs;
                }
                sentDirection = mask;
            }
        };
        const auto showLobby = [&] {
            if (roomState.empty()) return;
            const auto title = std::wstring(L"CrazyArcade Online | ") +
                cancelNotice +
                (peerLeftNotice ? std::wstring(PeerLeaveText(peerLeaveReason)) + L" | " : L"") +
                L"P" + std::to_wstring(onlinePlayerId) +
                L" | " + std::to_wstring(roomState[0]) + L"/2 | map " + std::to_wstring(roomState[3]) +
                L" | ready " + std::to_wstring(roomState[1]) + L"/" + std::to_wstring(roomState[2]) +
                (roomState[6] == onlinePlayerId ? L" | 1-3 map, " : L" | ") +
                L"A/D color, R ready, C cancel";
            SetWindowText(hWnd, title.c_str());
        };
        const auto showOnlineResult = [&] {
            clearCityHits();
            walkPreviewDirection = DIR_NONE;
            onlinePlaying = false;
            game_end = true;
            game_winner = onlineMap.stage == 1 ? onlineMap.forest.winner :
                onlineMap.stage == 2 ? static_cast<int>(onlineMap.city.result) : static_cast<int>(ice.result);
            const auto cause = onlineMap.stage == 1 ? L"Forest score" :
                onlineMap.stage == 2 ? L"City time expired" : L"Ice hearts depleted";
            const auto result = game_winner == 3 ? L"Draw" : game_winner == 1 ? L"P1 wins" : L"P2 wins";
            const auto title = std::wstring(L"CrazyArcade Online | ") + result + L" | " + cause;
            SetWindowText(hWnd, title.c_str());
        };

        switch (msg) {
        case WM_CHAR:
        case WM_LBUTTONDOWN:
            return 0;
        case WM_KEYDOWN:
        case WM_KEYUP: {
            const bool firstKeyDown = msg == WM_KEYDOWN && !(lParam & (1L << 30));
            if (firstKeyDown && wParam == VK_F5 && onlineMatchId && (onlinePlaying || game_end)) {
                if (resyncNotice != ManualResyncNotice::Pending) {
                    resyncNotice = ManualResyncNotice::Pending;
                    resyncNoticeUntil = GetTickCount64() + kManualResyncTimeoutMs;
                    manualResyncAttempts = 0;
                    InvalidateRect(hWnd, nullptr, FALSE);
                }
                return 0;
            }
            if (onlinePlaying) {
                if (IsWasdKey(wParam) && (firstKeyDown || msg == WM_KEYUP)) {
                    keyStates[wParam] = firstKeyDown;
                    sendDirection();
                } else if (wParam == VK_SPACE && firstKeyDown) {
                    sendDirection(true);
                }
                return 0;
            }
            if (!firstKeyDown || roomState.empty()) return 0;
            if (game_end) {
                if (wParam == 'R' && onlineMatchId && !rematchRequested && !rematchReady[onlinePlayerId - 1])
                    rematchRequested = send(PacketType::CS_REMATCH, onlineMatchId, {});
                return 0;
            }
            if (wParam == 'C' || (!onlineMatchId && wParam == 'R')) {
                send(PacketType::CS_READY, 0, {static_cast<std::uint8_t>(wParam == 'R')});
            } else if (!onlineMatchId) {
                if (wParam >= '1' && wParam <= '3' && roomState[6] == onlinePlayerId) {
                    send(PacketType::CS_SELECT, 0, {static_cast<std::uint8_t>(SelectKind::Map),
                                                   static_cast<std::uint8_t>(wParam - '0')});
                } else if (wParam == 'A' || wParam == 'D') {
                    const int current = requestedColor < 0 ? roomState[3 + onlinePlayerId] : requestedColor;
                    const auto color = static_cast<std::uint8_t>((current + (wParam == 'A' ? 6 : 1)) % 7);
                    if (send(PacketType::CS_SELECT, 0, {static_cast<std::uint8_t>(SelectKind::Color), color}))
                        requestedColor = color;
                }
            }
            return 0;
        }
        case WM_KILLFOCUS:
            for (bool& key : keyStates) key = false;
            sendDirection();
            break;
        case WM_TIMER: {
            if (wParam != kOnlineTimer) return 0;
            const auto now = GetTickCount64();
            if (onlinePlayerId && now >= nextHeartbeat) {
                send(PacketType::CS_HEARTBEAT, 0, {});
                nextHeartbeat = now + kHeartbeatIntervalSeconds * 1000;
            }
            if (onlinePlaying && lastHeartbeatReply && now - lastHeartbeatReply >= kMatchTimeoutSeconds * 1000) {
                serverTimedOut = true;
                onlineConnection->Stop();
            }
            bool redraw = false, invalid = false;
            if (resyncNotice != ManualResyncNotice::Hidden && now >= resyncNoticeUntil) {
                if (resyncNotice == ManualResyncNotice::Pending) {
                    resyncNotice = ManualResyncNotice::TimedOut;
                    resyncNoticeUntil = now + kResyncNoticeMs;
                } else {
                    resyncNotice = ManualResyncNotice::Hidden;
                }
                redraw = true;
            }
            const bool manualRequestDue = resyncNotice == ManualResyncNotice::Pending &&
                manualResyncAttempts < kManualResyncAttempts;
            // A queued manual request uses the next eligible send in place of a scheduled poll.
            if (onlineMatchId && (onlinePlaying || game_end) &&
                now >= (manualRequestDue ? nextManualResync : nextResync)) {
                if (requestFullState(now) && manualRequestDue) ++manualResyncAttempts;
                nextResync = now + (recoveryPending ? 1000 : 3000);
            }
            std::wstring rejection;
            for (const auto& packet : onlineConnection->TakeReceived()) {
                const auto id = packet.header.matchId;
                const auto& payload = packet.payload;
                if (IsRetiredMatch(id, previousMatchId, onlineMatchId)) continue;
                switch (packet.header.packetType) {
                case PacketType::SC_HEARTBEAT:
                    invalid = id || !onlinePlayerId || !payload.empty();
                    if (!invalid) lastHeartbeatReply = now;
                    break;
                case PacketType::SC_WELCOME:
                    invalid = id || onlinePlayerId || payload.size() != 1 || payload[0] < 1 || payload[0] > 2;
                    if (!invalid) {
                        onlinePlayerId = payload[0];
                        game_started = true;
                        redraw = true;
                    }
                    break;
                case PacketType::SC_ROOM_STATE:
                    invalid = id || !onlinePlayerId || !ValidRoomStatePayload(payload);
                    if (!invalid) {
                        roomState = payload;
                        if (roomState[0] == 2 && peerLeftNotice) { peerLeftNotice = false; cancelNotice.clear(); }
                        if (!onlineMatchId) {
                            showLobby();
                            redraw = true;
                        }
                    }
                    break;
                case PacketType::SC_SNAPSHOT: {
                    invalid = !onlinePlayerId || onlineMatchId || id <= previousMatchId ||
                        roomState.empty() || !ApplyMapItemPacket(packet, onlineMap);
                    if (invalid) break;
                    clearOnlineDisplay();
                    peerLeftNotice = false;
                    cancelNotice.clear();
                    onlineMatchId = id;
                    requestedColor = -1;
                    for (int y = 0; y < MAP_TILES; ++y)
                        for (int x = 0; x < MAP_TILES; ++x)
                            board[y][x] = onlineMap.board[y][x];
                    InitOnlinePlayer(p1, 1, onlineMap.stage, roomState[4], onlineMap.abilities[0]);
                    InitOnlinePlayer(p2, 2, onlineMap.stage, roomState[5], onlineMap.abilities[1]);
                    ice = onlineMap.ice;
                    p1.SetCurrentApple(onlineMap.forest.carried[0]);
                    p2.SetCurrentApple(onlineMap.forest.carried[1]);
                    p1Applebox = onlineMap.forest.deposited[0];
                    p2Applebox = onlineMap.forest.deposited[1];
                    p1currentTime = onlineMap.city.remaining[0];
                    p2currentTime = onlineMap.city.remaining[1];
                    if (onlineMap.stage == 2) {
                        init_train(train);
                        ApplyOnlineTrain(train, onlineMap.city);
                    }
                    SetWindowText(hWnd, L"CrazyArcade Online | Waiting for both players, C cancel");
                    send(PacketType::CS_LOADED, onlineMatchId, {});
                    break;
                }
                case PacketType::SC_MATCH_START:
                    invalid = !onlineMatchId || id != onlineMatchId || onlinePlaying || !payload.empty();
                    if (!invalid) {
                        onlinePlaying = true;
                        lastHeartbeatReply = now;
                        for (bool& key : keyStates) key = false;
                    }
                    break;
                case PacketType::SC_PLAYER_STATE: {
                    PlayerFrame frame;
                    invalid = !onlinePlaying || id != onlineMatchId || !ReadPlayerState(payload, frame);
                    if (invalid || frame.tick <= playerTick) break;
                    playerTick = frame.tick;
                    applyOnlinePlayers(frame);
                    if (!selected_stage) {
                        selected_stage = onlineMap.stage;
                        PlaySound(nullptr, nullptr, 0);
                        const auto title = L"CrazyArcade Online | P" + std::to_wstring(onlinePlayerId) +
                            L" (WASD + Space)";
                        SetWindowText(hWnd, title.c_str());
                    }
                    redraw = true;
                    break;
                }
                case PacketType::SC_BOMB_STATE: {
                    BombFrame frame;
                    invalid = !onlineMatchId || id != onlineMatchId || !ReadBombState(payload, frame);
                    if (invalid || frame.sequence <= onlineBombFrame.sequence) break;
                    if (HasSequenceGap(onlineBombFrame.sequence, frame.sequence)) {
                        recoveryPending = true;
                        requestFullState(now);
                        nextResync = now + 1000;
                    }
                    bool placed = false, exploded = false;
                    for (const auto& view : frame.bombs) {
                        const auto previous = std::find_if(onlineBombFrame.bombs.begin(), onlineBombFrame.bombs.end(),
                            [&](const BombView& b) { return b.id == view.id; });
                        placed |= previous == onlineBombFrame.bombs.end() && view.state == 1;
                        exploded |= view.state == 2 &&
                            (previous == onlineBombFrame.bombs.end() || previous->state != 2);
                    }
                    ApplyBombOccupancy(onlineMap.board, frame);
                    for (int y = 0; y < MAP_TILES; ++y)
                        for (int x = 0; x < MAP_TILES; ++x)
                            board[y][x] = onlineMap.board[y][x];
                    p1bombs.clear();
                    p2bombs.clear();
                    for (const auto& view : frame.bombs) {
                        Bomb display;
                        display.ApplyOnlineState(view.col, view.row, view.state, view.time,
                                                 view.left, view.right, view.up, view.down);
                        (view.owner == 1 ? p1bombs : p2bombs).push_back(display);
                    }
                    onlineBombFrame = std::move(frame);
                    if (exploded)
                        PlaySound(TEXT("..\\..\\CrazyArcade\\Resource\\Sound\\Bubble.wav"), nullptr, SND_FILENAME | SND_ASYNC);
                    else if (placed)
                        PlaySound(TEXT("..\\..\\CrazyArcade\\Resource\\Sound\\Ballon.wav"), nullptr, SND_FILENAME | SND_ASYNC);
                    redraw = true;
                    break;
                }
                case PacketType::SC_FULL_STATE: {
                    FullState state;
                    invalid = !onlineMatchId || id != onlineMatchId || !ReadFullState(payload, state);
                    if (invalid) break;
                    if ((game_end && !state.finished) ||
                        !IsNewFullState(state, fullStateSequence, playerTick, onlineBombFrame.sequence)) break;
                    fullStateSequence = state.sequence;
                    recoveryPending = false;
                    onlineMap = state.map;
                    playerTick = state.players.tick;
                    applyOnlinePlayers(state.players);
                    ApplyOnlineAbilities(p1, onlineMap.abilities[0]);
                    ApplyOnlineAbilities(p2, onlineMap.abilities[1]);
                    for (int i = 0; i < 3; ++i) {
                        p1_current_item[i] = state.pickupCounts[0][i];
                        p2_current_item[i] = state.pickupCounts[1][i];
                    }
                    for (int y = 0; y < MAP_TILES; ++y)
                        for (int x = 0; x < MAP_TILES; ++x) board[y][x] = onlineMap.board[y][x];
                    p1bombs.clear();
                    p2bombs.clear();
                    for (const auto& view : state.bombs.bombs) {
                        Bomb display;
                        display.ApplyOnlineState(view.col, view.row, view.state, view.time,
                                                 view.left, view.right, view.up, view.down);
                        (view.owner == 1 ? p1bombs : p2bombs).push_back(display);
                    }
                    onlineBombFrame = std::move(state.bombs);
                    ice = onlineMap.ice;
                    p1.SetCurrentApple(onlineMap.forest.carried[0]);
                    p2.SetCurrentApple(onlineMap.forest.carried[1]);
                    p1Applebox = onlineMap.forest.deposited[0];
                    p2Applebox = onlineMap.forest.deposited[1];
                    if (onlineMap.stage == 2) {
                        p1currentTime = onlineMap.city.remaining[0];
                        p2currentTime = onlineMap.city.remaining[1];
                        ApplyOnlineTrain(train, onlineMap.city);
                    }
                    if (state.finished) {
                        if (!game_end) showOnlineResult();
                    } else {
                        onlinePlaying = true;
                    }
                    if (!selected_stage) selected_stage = onlineMap.stage;
                    if (resyncNotice == ManualResyncNotice::Pending && manualResyncAttempts) {
                        // Automatic and manual requests share a reply, so report the applied state only.
                        resyncNotice = ManualResyncNotice::Applied;
                        resyncNoticeUntil = now + kResyncNoticeMs;
                    }
                    redraw = true;
                    break;
                }
                case PacketType::SC_REMATCH_STATE:
                    invalid = !onlineMatchId || id != onlineMatchId || !ValidRematchStatePayload(payload);
                    if (!invalid) {
                        rematchReady[0] = payload[0] != 0;
                        rematchReady[1] = payload[1] != 0;
                        redraw = true;
                    }
                    break;
                case PacketType::SC_MATCH_CANCEL:
                    invalid = !onlineMatchId || id != onlineMatchId || !ValidCancelPayload(payload);
                    if (!invalid) {
                        const auto reason = static_cast<CancelReason>(payload[0]);
                        cancelNotice = reason == CancelReason::Timeout ? L"경기 준비 시간 초과 | " :
                            reason == CancelReason::Unready ? L"준비 취소로 경기 중단 | " :
                            reason == CancelReason::Rematch ? L"재경기 준비 | " : L"상대 이탈로 경기 중단 | ";
                        clearOnlineDisplay();
                        onlineMap = MapItemState{};
                        previousMatchId = onlineMatchId;
                        onlineMatchId = 0;
                        onlinePlaying = false;
                        selected_stage = 0;
                        redraw = true;
                    }
                    break;
                case PacketType::SC_PEER_LEFT:
                    invalid = id || !onlinePlayerId || !ValidLeavePayload(payload) || payload[0] == onlinePlayerId;
                    if (!invalid) {
                        peerLeftNotice = true;
                        peerLeaveReason = static_cast<LeaveReason>(payload[1]);
                        clearCityHits();
                        redraw = true;
                        walkPreviewDirection = DIR_NONE;
                        if (!onlineMatchId) showLobby();
                    }
                    break;
                case PacketType::SC_STATE:
                case PacketType::SC_EVENT:
                case PacketType::SC_MATCH_END: {
                    if (packet.header.packetType == PacketType::SC_EVENT &&
                        !payload.empty() && payload[0] == kCityHitEventKind) {
                        if (!onlinePlaying || game_end || id != onlineMatchId || onlineMap.stage != 2 ||
                            onlineMap.city.result != CityResult::Playing) break;
                        CityHitEvent hit;
                        invalid = !ReadCityHitEvent(payload, hit);
                        if (invalid || hit.sequence <= lastCityHit) break;
                        lastCityHit = hit.sequence;
                        const auto now = GetTickCount64();
                        cityHitUntil[hit.playerId - 1] = now + 500;
                        (hit.playerId == 1 ? p1 : p2).SetIsHit(true);
                        cityHitSoundUntil = now + 1000;
                        redraw = true;
                        break;
                    }
                    ItemPickup pickup;
                    invalid = !onlineMatchId || id != onlineMatchId || !ApplyMapItemPacket(packet, onlineMap, &pickup);
                    if (!invalid) {
                        if (packet.header.packetType == PacketType::SC_EVENT) {
                            for (int y = 0; y < MAP_TILES; ++y)
                                for (int x = 0; x < MAP_TILES; ++x)
                                    board[y][x] = onlineMap.board[y][x];
                        }
                        ice = onlineMap.ice;
                        p1.SetCurrentApple(onlineMap.forest.carried[0]);
                        p2.SetCurrentApple(onlineMap.forest.carried[1]);
                        p1Applebox = onlineMap.forest.deposited[0];
                        p2Applebox = onlineMap.forest.deposited[1];
                        if (onlineMap.stage == 2) {
                            p1currentTime = onlineMap.city.remaining[0];
                            p2currentTime = onlineMap.city.remaining[1];
                            ApplyOnlineTrain(train, onlineMap.city);
                        }
                        if (pickup.playerId && pickup.item < kCityClockItem) {
                            auto& player = pickup.playerId == 1 ? p1 : p2;
                            auto& itemCounts = pickup.playerId == 1 ? p1_current_item : p2_current_item;
                            ApplyOnlineAbilities(player, onlineMap.abilities[pickup.playerId - 1]);
                            ++itemCounts[pickup.item - 1];
                        }
                        if (packet.header.packetType == PacketType::SC_MATCH_END && !game_end) showOnlineResult();
                        redraw = true;
                    }
                    break;
                }
                case PacketType::SC_ERROR: {
                    const auto code = payload.size() == 2 ? static_cast<ErrorCode>(PayloadWord(payload.data())) :
                        static_cast<ErrorCode>(0);
                    if (!id && code == ErrorCode::SelectionDenied) break;
                    if (!id && ErrorText(code)) {
                        const std::string reason = ErrorText(code);
                        rejection.assign(reason.begin(), reason.end());
                        onlineConnection->Stop();
                    } else {
                        invalid = true;
                    }
                    break;
                }
                default:
                    invalid = true;
                    break;
                }
                if (invalid || !rejection.empty()) break;
            }
            if (invalid || !rejection.empty() || onlineConnection->Ended()) {
                std::wstring message = L"서버와의 연결이 끊어졌습니다.";
                if (invalid) message = L"서버 응답을 처리할 수 없습니다.";
                else if (!rejection.empty()) message = L"서버가 접속을 거부했습니다. (" + rejection + L")";
                else if (!onlinePlayerId) message = L"서버에 접속할 수 없습니다. IPv4 주소와 서버 실행 상태를 확인하세요.";
                else if (serverTimedOut) message = L"서버 응답 시간이 초과되었습니다.";

                KillTimer(hWnd, kOnlineTimer);
                onlineConnection.reset();
                clearOnlineDisplay();
                if (onlineMatchId || previousMatchId) {
                    ResourceManager::SetBitmap(BitmapID::Player1Moving, LoadBitmap(g_hInst, MAKEINTRESOURCE(IDB_BITMAP_PLAYER)));
                    ResourceManager::SetBitmap(BitmapID::Player2Moving, LoadBitmap(g_hInst, MAKEINTRESOURCE(IDB_BITMAP_PLAYER)));
                }
                p1.SetColor(0);
                p2.SetColor(0);
                onlinePlayerId = 0;
                onlineMatchId = previousMatchId = 0;
                nextHeartbeat = lastHeartbeatReply = 0;
                peerLeftNotice = serverTimedOut = false;
                requestedColor = -1;
                roomState.clear();
                cancelNotice.clear();
                onlineMap = MapItemState{};
                onlinePlaying = false;
                selected_stage = 0;
                game_started = false;
                SetWindowText(hWnd, lpszWindowName);
                ShowWindow(onlineButton, SW_SHOW);
                SetWindowText(onlineStatus, message.c_str());
                ShowWindow(onlineStatus, SW_SHOW);
                InvalidateRect(hWnd, nullptr, FALSE);
                PlaySound(TEXT("..\\..\\CrazyArcade\\Resource\\Sound\\Login.wav"), NULL, SND_LOOP | SND_ASYNC);
                return 0;
            }
            if (walkPreviewDirection != DIR_NONE &&
                (now >= walkPreviewUntil || !CanPreviewOnlineWalk(localPlayer, walkPreviewDirection, board))) {
                walkPreviewDirection = DIR_NONE;
                redraw = true;
            }
            for (int i = 0; i < 2; ++i) {
                if (!cityHitUntil[i]) continue;
                if (now >= cityHitUntil[i]) {
                    cityHitUntil[i] = 0;
                    (i == 0 ? p1 : p2).SetIsHit(false);
                }
                redraw = true;
            }
            // Let the existing Bomb sound finish on the shared PlaySound channel.
            if (cityHitSoundUntil &&
                (now >= cityHitSoundUntil ||
                 PlaySound(TEXT("..\\..\\CrazyArcade\\Resource\\Sound\\Die.wav"), nullptr,
                           SND_FILENAME | SND_ASYNC | SND_NOSTOP | SND_NODEFAULT))) {
                cityHitSoundUntil = 0;
            }
            if (redraw) InvalidateRect(hWnd, nullptr, FALSE);
            return 0;
        }
        case WM_DESTROY:
            KillTimer(hWnd, kOnlineTimer);
            onlineConnection->Stop();
            break;
        }
    }

    switch (msg) {
    case WM_CREATE: {
        onlineButton = CreateWindowW(L"BUTTON", L"온라인 접속", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
            24, 12, 220, 42, hWnd, reinterpret_cast<HMENU>(IDC_ONLINE_CONNECT), g_hInst, nullptr);
        onlineStatus = CreateWindowW(L"STATIC", nullptr, WS_CHILD | SS_LEFT | SS_NOPREFIX,
            24, 12, 220, 48, hWnd, reinterpret_cast<HMENU>(IDC_ONLINE_STATUS), g_hInst, nullptr);
        const auto font = reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT));
        SendMessage(onlineButton, WM_SETFONT, font, FALSE);
        SendMessage(onlineStatus, WM_SETFONT, font, FALSE);
        p1_check_color_pos = 270;
        p2_check_color_pos = 270;
        p1.SetColor(0);
		p2.SetColor(0);
        const auto create = reinterpret_cast<const CREATESTRUCT*>(lParam);
        serverAddress = *static_cast<const std::string*>(create->lpCreateParams);
        if (!serverAddress.empty()) startOnline();
        else PlaySound(TEXT("..\\..\\CrazyArcade\\Resource\\Sound\\Login.wav"), NULL, SND_LOOP | SND_ASYNC);
        return 0;
    }
    case WM_SIZE: {
        const int height = HIWORD(lParam);
        const bool compact = height < 520;
        const int top = compact ? 12 : (std::min)(690, height - 58);
        SetWindowPos(onlineButton, nullptr, 24, top, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        const int statusWidth = (std::max)(0, (std::min)(220, LOWORD(lParam) - 48));
        const int statusTop = compact ? top + 46 : top - 54;
        SetWindowPos(onlineStatus, nullptr, 24, statusTop, statusWidth, 48, SWP_NOZORDER | SWP_NOACTIVATE);
        break;
    }
    case WM_COMMAND:
        if (!game_started && LOWORD(wParam) == IDC_ONLINE_CONNECT && HIWORD(wParam) == BN_CLICKED) {
            if (DialogBoxParam(g_hInst, MAKEINTRESOURCE(IDD_ONLINE_CONNECT), hWnd, OnlineConnectDialog,
                reinterpret_cast<LPARAM>(&serverAddress)) == IDOK) {
                startOnline();
            }
            return 0;
        }
        
        break;
    case WM_KEYDOWN:
        if (wParam < 256) keyStates[wParam] = true;
        if (game_end) break;
        if (game_started && selected_stage) {
            if (wParam == VK_SPACE || wParam == VK_RETURN) {
                Player& player = wParam == VK_SPACE ? p1 : p2;
                auto& bombs = wParam == VK_SPACE ? p1bombs : p2bombs;
                if (static_cast<int>(bombs.size()) < player.GetMaxBomb()) {
                    Bomb newBomb;
                    if (newBomb.make_Bomb(player, board)) {
                        bombs.push_back(newBomb);
                        PlaySound(NULL, NULL, NULL);
                        PlaySound(TEXT("..\\..\\CrazyArcade\\Resource\\Sound\\Ballon.wav"), NULL, SND_ASYNC);
                    }
                }
            }
        }
        else if (game_started) {
            if (wParam == VK_LEFT) {
                if (p2_check_color_pos > 270) {
					p2_check_color_pos -= 155;
                    p2.SetColor(p2.GetColor() - 1);
                }
            }
            else if (wParam == VK_RIGHT) {
                if (p2_check_color_pos < 1200) {
                    p2_check_color_pos += 155;
                    p2.SetColor(p2.GetColor() + 1);
                }
            }
        }
        if (selected_stage == 1) {
            p1.on_applebox(&p1, &p1Applebox, kForestBasketColumn[0], kForestBasketRow);
            p2.on_applebox(&p2, &p2Applebox, kForestBasketColumn[1], kForestBasketRow);
			if (p1Applebox >= kForestWinningTotal) {
				//p1승리 이제 win메시지 띄우고 전부 초기화
                game_end = true;
                game_winner = 1;
			}
            else if (p2Applebox >= kForestWinningTotal) {
                //p2승리 이제 win메시지 띄우고 전부 초기화
                game_end = true;
				game_winner = 2;
            }
        }
	
        // The game timer already redraws movement; key autorepeat needs no extra paint.
        // Keep the existing menu, bomb and apple-box key handling above.
        if (selected_stage == 0 || !IsMovementKey(wParam))
            InvalidateRect(hWnd, NULL, FALSE);
        break;
    case WM_KEYUP:
        if (wParam < 256) keyStates[wParam] = false;
        break;
    case WM_TIMER: {
        if (game_end) break;
        switch (wParam) {
        case 1: {
            
            if (selected_stage) {
                int p1Direction = GetMovementDirection(keyStates, 'W', 'S', 'A', 'D');
                HandlePlayerMovement(p1, p1Direction, board);
                UpdatePlayerPosition(p1, p1.Getspeed()/8.0f);

                int p2Direction = GetMovementDirection(keyStates, VK_UP, VK_DOWN, VK_LEFT, VK_RIGHT);
                HandlePlayerMovement(p2, p2Direction, board);
                UpdatePlayerPosition(p2, p2.Getspeed()/8.0f);

                int temp = -1;
                temp=p1.collision_item(&p1, board, p1currentTime)-1;
				if (temp >= 0 && temp < 3) { // 아이템이 유효한 범위 내에 있는지 확인
					p1_current_item[temp]++; // 아이템 개수 증가
                    PlaySound(NULL, NULL, NULL);
                    PlaySound(TEXT("..\\..\\CrazyArcade\\Resource\\Sound\\Acting.wav"), NULL, SND_ASYNC);
				}
				
               temp= p2.collision_item(&p2, board, p2currentTime)-1;
			
               if (temp >= 0 && temp < 3) { // 아이템이 유효한 범위 내에 있는지 확인
				   p2_current_item[temp]++; // 아이템 개수 증가
                   PlaySound(NULL, NULL, NULL);
                   PlaySound(TEXT("..\\..\\CrazyArcade\\Resource\\Sound\\Acting.wav"), NULL, SND_ASYNC);
               }
            }
            frameCount++;

            DWORD currentTime = GetTickCount();
            if (currentTime - lastTime >= 1000) { // 1초 지남
                currentFPS = frameCount;
                frameCount = 0;
                lastTime = currentTime;
            }
            if (selected_stage == 2) {
                if (move_train(train)) {
                    make_item(train, board);

                }
                move_item(train, board);
				if (train.is_spawned) {
                    if (!train.collisionP1) {
                        if (p1.collision_train(&p1, train, board, p1currentTime)) {
                            train.collisionP1 = true; // 플레이어 1과 충돌한 경우
                            PlaySound(NULL, NULL, NULL);
                            PlaySound(TEXT("..\\..\\CrazyArcade\\Resource\\Sound\\Die.wav"), NULL, SND_ASYNC);
                        }
                    }
				}
				if (train.is_spawned) {
                    if (!train.collisionP2) {
                        if (p2.collision_train(&p2, train, board, p2currentTime)) {
                            train.collisionP2 = true; // 플레이어 2와 충돌한 경우
                            PlaySound(NULL, NULL, NULL);
                            PlaySound(TEXT("..\\..\\CrazyArcade\\Resource\\Sound\\Die.wav"), NULL, SND_ASYNC);
                        }
                    }
				}
			
			
				
                p1Time++;
                p2Time++;
                if (p1Time >= 50) {
                    p1Time = 0;
                    p1currentTime--;
                }
                if (p2Time >= 50) {
                    p2Time = 0;
                    p2currentTime--;
                }

				if (p1currentTime <= 0) {
					game_end = true;
					game_winner = 2; // 플레이어 2 승리
					KillTimer(hWnd, 1); // 타이머 중지
					KillTimer(hWnd, 2); // 타이머 중지
                    PlaySound(NULL, NULL, NULL);
                    PlaySound(TEXT("..\\..\\CrazyArcade\\Resource\\Sound\\Win.wav"), NULL, SND_ASYNC);
				}
				else if (p2currentTime <= 0) {
					game_end = true;
					game_winner = 1; // 플레이어 1 승리
                    KillTimer(hWnd, 1); // 타이머 중지
                    KillTimer(hWnd, 2); // 타이머 중지
                    PlaySound(NULL, NULL, NULL);
                    PlaySound(TEXT("..\\..\\CrazyArcade\\Resource\\Sound\\Win.wav"), NULL, SND_ASYNC);
				}
            }
           
            
        }
            break;
        case 2:
           
        {//충돌 시 깜빡이는거 구현하려고 필요한거
            if (p1.GetIsHit()) {
                p1_hit_cnt++;
                if (p1_hit_cnt >= 10) {
                    p1.SetIsHit(false);
                    p1_hit_cnt = 0;
                }
            }
            if (p2.GetIsHit()) {
                p2_hit_cnt++;
                if (p2_hit_cnt >= 10) {
                    p2.SetIsHit(false);
                    p2_hit_cnt = 0;
                }

            }
        }
            // Advance all timers before resolving newly started explosions.
            for (Bomb& bomb : p1bombs) bomb.tick_Bomb();
            for (Bomb& bomb : p2bombs) bomb.tick_Bomb();
            for (Bomb& bomb : p1bombs) {
                if (bomb.GetState() == 2 && bomb.GetTime() == 10)
                    update_BombExplosion(bomb, board, &p1, selected_stage == 1);
            }
            for (Bomb& bomb : p2bombs) {
                if (bomb.GetState() == 2 && bomb.GetTime() == 10)
                    update_BombExplosion(bomb, board, &p2, selected_stage == 1);
            }

            //플레이어 폭탄 충돌
            for (int i = 0;i < p1bombs.size();++i) {
                // 자기 물풍선도 상대 물풍선과 같은 피해를 한 번만 적용한다.
                if (p1bombs[i].GetState() == 2 &&
                    !p1bombs[i].GetIsCollisionOwner() &&
                    p1bombs[i].collision_bomb_player(p1bombs[i], p1)) {
                    if (!p1.GetIsHit()) {
                        PlaySound(NULL, NULL, NULL);
                        PlaySound(TEXT("..\\..\\CrazyArcade\\Resource\\Sound\\Die.wav"), NULL, SND_ASYNC);
                    }
                    p1.SetIsHit(true);
                    if (selected_stage == 1) {
                        p1.LoseApples();
                    }
                    else if (selected_stage == 2) {
                        p1currentTime -= 2;
                    }
                    else if (selected_stage == 3) {
                        ApplyIceHit(ice, 1);
                    }
                    if (selected_stage == 2 && p1currentTime <= 0) {
                        game_end = true;
                        game_winner = 2;
                        PlaySound(NULL, NULL, NULL);
                        PlaySound(TEXT("..\\..\\CrazyArcade\\Resource\\Sound\\Win.wav"), NULL, SND_ASYNC);
                    }
                    p1bombs[i].SetIsCollisionOwner(true);
                }

				if (!p1bombs.data()[i].GetIsCollisionPlayer()&&p1bombs.data()[i].GetState() == 2) {
                    if (p1bombs.data()[i].collision_bomb_player(p1bombs.data()[i], p2)) {
                        if (p2.GetIsHit() == false) {
                            PlaySound(NULL, NULL, NULL);
                            PlaySound(TEXT("..\\..\\CrazyArcade\\Resource\\Sound\\Die.wav"), NULL, SND_ASYNC);
                        }
						p2.SetIsHit(true); // 플레이어 2가 폭탄에 맞음
                       
                        if (selected_stage == 1) {
							//스테이지 1 충돌 처리
                            if (p2.GetCurrentApple() > 0) {
                                p2.LoseApples();
                            }
                            p1bombs.data()[i].SetIsCollisionPlayer(true); // 플레이어 2와 충돌한 경우
                        }
                        else if (selected_stage == 2) {
                            //스테이지 2 충돌 처리
							p2currentTime-=2;

							if (p2currentTime <= 0) {
								game_end = true;
								game_winner = 1; // 플레이어 1 승리
                                PlaySound(NULL, NULL, NULL);
                                PlaySound(TEXT("..\\..\\CrazyArcade\\Resource\\Sound\\Win.wav"), NULL, SND_ASYNC);
							}
                            p1bombs.data()[i].SetIsCollisionPlayer(true);
                        }
                        else if (selected_stage == 3) {
                            //스테이지 3 충돌 처리
                            ApplyIceHit(ice, 2);
                            p1bombs.data()[i].SetIsCollisionPlayer(true); // 플레이어 2와 충돌한 경우
                        }
                    }
				}
            }
          
            
                for (int i = 0;i < p2bombs.size();++i) {
                // 자기 물풍선도 상대 물풍선과 같은 피해를 한 번만 적용한다.
                if (p2bombs[i].GetState() == 2 &&
                    !p2bombs[i].GetIsCollisionOwner() &&
                    p2bombs[i].collision_bomb_player(p2bombs[i], p2)) {
                    if (!p2.GetIsHit()) {
                        PlaySound(NULL, NULL, NULL);
                        PlaySound(TEXT("..\\..\\CrazyArcade\\Resource\\Sound\\Die.wav"), NULL, SND_ASYNC);
                    }
                    p2.SetIsHit(true);
                    if (selected_stage == 1) {
                        p2.LoseApples();
                    }
                    else if (selected_stage == 2) {
                        p2currentTime -= 2;
                    }
                    else if (selected_stage == 3) {
                        ApplyIceHit(ice, 2);
                    }
                    if (selected_stage == 2 && p2currentTime <= 0) {
                        game_end = true;
                        game_winner = 1;
                        PlaySound(NULL, NULL, NULL);
                        PlaySound(TEXT("..\\..\\CrazyArcade\\Resource\\Sound\\Win.wav"), NULL, SND_ASYNC);
                    }
                    p2bombs[i].SetIsCollisionOwner(true);
                }

                    if (!p2bombs.data()[i].GetIsCollisionPlayer() && p2bombs.data()[i].GetState() == 2) {
						
                        if (p2bombs.data()[i].collision_bomb_player(p2bombs.data()[i], p1)) {
                            if (p1.GetIsHit() == false) {
                                PlaySound(NULL, NULL, NULL);
                                PlaySound(TEXT("..\\..\\CrazyArcade\\Resource\\Sound\\Die.wav"), NULL, SND_ASYNC);
                            }
                            p1.SetIsHit(true); // 플레이어 1이 폭탄에 맞음
                            
                            //스테이지 별 충돌 처리
                            if (selected_stage == 1) {
                                //스테이지 1 충돌 처리
                                if (p1.GetCurrentApple() > 0) {
                                    p1.LoseApples();
                                }
                                p2bombs.data()[i].SetIsCollisionPlayer(true); // 플레이어 1과 충돌한 경우
                            }
							else if (selected_stage == 2) {
								//스테이지 2 충돌 처리
								p1currentTime-=2;
								if (p1currentTime <= 0) {
									game_end = true;
									game_winner = 2; // 플레이어 2 승리
                                    PlaySound(NULL, NULL, NULL);
                                    PlaySound(TEXT("..\\..\\CrazyArcade\\Resource\\Sound\\Win.wav"), NULL, SND_ASYNC);
								}
                                p2bombs.data()[i].SetIsCollisionPlayer(true);
							}
							else if (selected_stage == 3) {
								//스테이지 3 충돌 처리
                                ApplyIceHit(ice, 1);
                                p2bombs.data()[i].SetIsCollisionPlayer(true); // 플레이어 1과 충돌한 경우
							}
                        }
                    }
                }
            
            
            // Resolve after every bomb in this update has applied its damage.
            if (selected_stage == 3 && FinishIceTick(ice)) {
                game_end = true;
                game_winner = static_cast<int>(ice.result);
                KillTimer(hWnd, 1);
                KillTimer(hWnd, 2);
                PlaySound(NULL, NULL, NULL);
                PlaySound(TEXT("..\\..\\CrazyArcade\\Resource\\Sound\\Win.wav"), NULL, SND_ASYNC);
            }

            // Remove inactive bombs after hit processing, without skipping entries.
            for (int i = static_cast<int>(p1bombs.size()) - 1; i >= 0; --i) {
                if (p1bombs[i].GetState() == 0)
                    p1bombs.erase(p1bombs.begin() + i);
            }
            for (int i = static_cast<int>(p2bombs.size()) - 1; i >= 0; --i) {
                if (p2bombs[i].GetState() == 0)
                    p2bombs.erase(p2bombs.begin() + i);
            }

            break;
            }
   
        InvalidateRect(hWnd, NULL, FALSE);
        break;
    }
    case WM_LBUTTONDOWN: {
        const SIZE startScreen = StartScreenSize(hWnd);
        const POINT click{MulDiv(static_cast<short>(LOWORD(lParam)), 1500, startScreen.cx),
            MulDiv(static_cast<short>(HIWORD(lParam)), 900, startScreen.cy)};
        // Map the displayed start screen back to the button bounds in its original layout.
        constexpr RECT startButton{270, 620, 448, 798};
        constexpr RECT exitButton{1052, 620, 1240, 798};
        if (!game_started && PtInRect(&startButton, click)) {
            ShowWindow(onlineButton, SW_HIDE);
            ShowWindow(onlineStatus, SW_HIDE);
            SetFocus(hWnd);
            PlaySound(NULL, NULL, NULL);
			PlaySound(TEXT("..\\..\\CrazyArcade\\Resource\\Sound\\Menu.wav"), NULL, SND_ASYNC | SND_LOOP);
            game_started = true;
        }
        else if (!game_started && PtInRect(&exitButton, click)) {
            PostQuitMessage(0);
        }
        InvalidateRect(hWnd, NULL, FALSE);
        break;
    }
    case WM_CHAR:
       
        if (game_started && selected_stage == 0) {
            if (wParam == '1') {
                selected_stage = 1;
                PlaySound(NULL, NULL, NULL);
                PlaySound(TEXT("..\\..\\CrazyArcade\\Resource\\Sound\\GameStart.wav"), NULL, SND_ASYNC );
                
                const auto p1_start_point = PlayerStartCell(1, 1);
                const auto p2_start_point = PlayerStartCell(1, 2);
                int hueFilterMin = 0;   // 원하는 색 필터 범위
                int hueFilterMax = 360;
             
                HBITMAP original = ResourceManager::GetBitmap(BitmapID::Player1Moving);
                
                HBITMAP recolored = AdjustBitmapHueWithFilter(original, p1.GetColor(), hueFilterMin, 20);
                ResourceManager::SetBitmap(BitmapID::Player1Moving, recolored);

				original = ResourceManager::GetBitmap(BitmapID::Player2Moving);
				recolored = AdjustBitmapHueWithFilter(original, p2.GetColor(), hueFilterMin, 20);
				ResourceManager::SetBitmap(BitmapID::Player2Moving, recolored);

                p1.Init_Player({p1_start_point.x, p1_start_point.y});
                p2.Init_Player({p2_start_point.x, p2_start_point.y});
                p2.SetPlayerNum(2);
                init_board_Forest(board);
               
                SetTimer(hWnd, TIMER_ID, TIMER_INTERVAL, NULL);
                SetTimer(hWnd, 2, 50, NULL);
              
              
            }
            else  if (wParam == '2') {
                PlaySound(NULL, NULL, NULL);
                PlaySound(TEXT("..\\..\\CrazyArcade\\Resource\\Sound\\GameStart.wav"), NULL, SND_ASYNC);
                selected_stage = 2;
                const auto p1_start_point = PlayerStartCell(2, 1);
                const auto p2_start_point = PlayerStartCell(2, 2);
				init_board_City(board);
                p1.Init_Player({p1_start_point.x, p1_start_point.y});
                p2.Init_Player({p2_start_point.x, p2_start_point.y});
				init_train(train);
                p1currentTime = 30;
				p2currentTime = 30;
                int hueFilterMin = 0;   // 원하는 색 필터 범위
                int hueFilterMax = 360;
                HBITMAP original = ResourceManager::GetBitmap(BitmapID::Player1Moving);

                HBITMAP recolored = AdjustBitmapHueWithFilter(original, p1.GetColor(), hueFilterMin, 20);
                ResourceManager::SetBitmap(BitmapID::Player1Moving, recolored);

                original = ResourceManager::GetBitmap(BitmapID::Player2Moving);
                recolored = AdjustBitmapHueWithFilter(original, p2.GetColor(), hueFilterMin, 20);
                ResourceManager::SetBitmap(BitmapID::Player2Moving, recolored);
                p2.SetPlayerNum(2);
                SetTimer(hWnd, TIMER_ID, TIMER_INTERVAL, NULL);
                SetTimer(hWnd, 2, 50, NULL);
            }
            else  if (wParam == '3') {
                PlaySound(NULL, NULL, NULL);
                PlaySound(TEXT("..\\..\\CrazyArcade\\Resource\\Sound\\GameStart.wav"), NULL, SND_ASYNC);
                selected_stage = 3;
                const auto p1_start_point = PlayerStartCell(3, 1);
                const auto p2_start_point = PlayerStartCell(3, 2);
                int hueFilterMin = 0;   // 원하는 색 필터 범위
                int hueFilterMax = 360;

                HBITMAP original = ResourceManager::GetBitmap(BitmapID::Player1Moving);

                HBITMAP recolored = AdjustBitmapHueWithFilter(original, p1.GetColor(), hueFilterMin, 20);
                ResourceManager::SetBitmap(BitmapID::Player1Moving, recolored);

                original = ResourceManager::GetBitmap(BitmapID::Player2Moving);
                recolored = AdjustBitmapHueWithFilter(original, p2.GetColor(), hueFilterMin, 20);
                ResourceManager::SetBitmap(BitmapID::Player2Moving, recolored);

                p1.Init_Player({p1_start_point.x, p1_start_point.y});
                p2.Init_Player({p2_start_point.x, p2_start_point.y});
                ice = {};
                p2.SetPlayerNum(2);
                init_board_Ice(board);
                SetTimer(hWnd, TIMER_ID, TIMER_INTERVAL, NULL);
                SetTimer(hWnd, 2, 50, NULL);
            }
            else if (wParam == 'a') {
             if (game_started) {
                 
                    if (p1_check_color_pos > 270) {
                        p1_check_color_pos -= 155;
                        p1.SetColor(p1.GetColor() - 1);
                    }
               
                
                 }
            }
            else if (wParam == 'd') {
                if (game_started) {
                if (p1_check_color_pos < 1200) {
                    p1_check_color_pos += 155;
                    p1.SetColor(p1.GetColor() + 1);
                }
            }
                
            }
        }
        if (selected_stage) {
			
            if (wParam == 'r' && game_end) {
            //게임 리셋
				PlaySound(NULL, NULL, NULL);
                PlaySound(TEXT("..\\..\\CrazyArcade\\Resource\\Sound\\Login.wav"), NULL, SND_LOOP | SND_ASYNC);
            if (selected_stage == 1) {
                const auto p1_start_point = PlayerStartCell(1, 1);
                const auto p2_start_point = PlayerStartCell(1, 2);
                p1.Init_Player({p1_start_point.x, p1_start_point.y});
                p2.Init_Player({p2_start_point.x, p2_start_point.y});
                p1Applebox = 0;
                p2Applebox = 0;
            }
            selected_stage = 0;
            p1bombs;
            p2bombs;
            game_started = false;
            ShowWindow(onlineButton, SW_SHOW);
            game_end = false;
            game_winner = 0;
            p1_check_color_pos = 270;
            p2_check_color_pos = 270;
            p1Applebox = 0;
            p2Applebox = 0;
            for (int i = 0;i < 3;++i) {
				p1_current_item[i] = 0;
				p2_current_item[i] = 0;
            }
			p1bombs.clear();
			p2bombs.clear();
            //캐릭터 색상 원래대로 복구
			ResourceManager::SetBitmap(BitmapID::Player1Moving, LoadBitmap(g_hInst, MAKEINTRESOURCE(IDB_BITMAP_PLAYER)));
			ResourceManager::SetBitmap(BitmapID::Player2Moving, LoadBitmap(g_hInst, MAKEINTRESOURCE(IDB_BITMAP_PLAYER)));

			p1.SetColor(0);
			p2.SetColor(0);
			p1.SetCurrentApple(0);
			p2.SetCurrentApple(0);
			p1currentTime = 100;
			p2currentTime = 100;
		


			p1.SetPlayerNum(1);
			p2.SetPlayerNum(2);

            }
			
        }
        break;
    case WM_PAINT: {
      
            hdc = BeginPaint(hWnd, &ps);
            HDC mem = CreateCompatibleDC(hdc);
            HBITMAP bmp = CreateCompatibleBitmap(hdc, 1500, 900);
            HGDIOBJ oldBmp = SelectObject(mem, bmp);
            RECT rc = { 0,0,WINDOW_WIDTH,WINDOW_HEIGHT };
            FillRect(mem, &rc, (HBRUSH)GetStockObject(WHITE_BRUSH));
            if (!game_started) {
                
				// 게임이 시작되지 않은 상태에서의 처리
				HBITMAP loginBitmap = ResourceManager::GetBitmap(BitmapID::GameLogin);
				HDC loginDC = CreateCompatibleDC(mem);
				HBITMAP oldLoginBitmap = (HBITMAP)SelectObject(loginDC, loginBitmap);
				const SIZE startScreen = StartScreenSize(hWnd);
                StretchBlt(mem, 0, 0, startScreen.cx, startScreen.cy, loginDC, 0, 0, 800, 600, SRCCOPY);
				SelectObject(loginDC, oldLoginBitmap);
				DeleteDC(loginDC);
			
            }
            else if (game_started) {
				// 게임이 시작된 상태에서의 처리
                if (selected_stage == 0) {
					HBITMAP selectStageBitmap = ResourceManager::GetBitmap(BitmapID::StageSelect);
					HDC selectStageDC = CreateCompatibleDC(mem);
					HBITMAP oldSelectStageBitmap = (HBITMAP)SelectObject(selectStageDC, selectStageBitmap);
					StretchBlt(mem, 0, 0, 1500, 900, selectStageDC, 0, 0, 1500, 900, SRCCOPY);
					SelectObject(selectStageDC, oldSelectStageBitmap);

                    //체크표시 그리기
                    constexpr int checkWidth = 100, checkHeight = 50;
                    const auto drawCheck = [&](BitmapID id, int x, int y) {
                        HBITMAP bitmap = ResourceManager::GetBitmap(id);
                        HBITMAP oldBitmap = (HBITMAP)SelectObject(selectStageDC, bitmap);
                        TransparentBlt(mem, x, y, checkWidth, checkHeight, selectStageDC,
                            0, 0, 224, 150, RGB(255, 0, 255));
                        SelectObject(selectStageDC, oldBitmap);
                    };
                    if (onlineConnection) {
                        if (!roomState.empty()) {
                            // Swatch centers in the stage selection bitmap, in color-index order.
                            constexpr int colorCenters[] = {264, 421, 570, 730, 885, 1040, 1195};
                            const int centerX = colorCenters[roomState[3 + onlinePlayerId]];
                            drawCheck(onlinePlayerId == 1 ? BitmapID::Player1Check : BitmapID::Player2Check,
                                centerX - checkWidth / 2, 738 - checkHeight / 2);
                        }
                    } else {
                        drawCheck(BitmapID::Player1Check, p1_check_color_pos, 670);
                        drawCheck(BitmapID::Player2Check, p2_check_color_pos, 640);
                    }
                    DeleteDC(selectStageDC);
                }
				else if (selected_stage >= 1) {
                    Player* displayP1 = &p1;
                    Player* displayP2 = &p2;
                    Player walkPreview;
                    if (onlinePlaying && walkPreviewDirection != DIR_NONE && GetTickCount64() < walkPreviewUntil) {
                        Player*& localDisplay = onlinePlayerId == 2 ? displayP2 : displayP1;
                        // The preview only changes the rendered pose, at the confirmed position.
                        walkPreview = *localDisplay;
                        walkPreview.SetDir(walkPreviewDirection);
                        walkPreview.SetMoveCount(FirstOnlineWalkCount(walkPreview));
                        localDisplay = &walkPreview;
                    }
                    //공통UI 출력

					//게임 UI 출력
                    HBITMAP gameui = ResourceManager::GetBitmap(BitmapID::GameUi);
                    HDC uiDC = CreateCompatibleDC(mem);
                    HBITMAP oldUIBitmap = (HBITMAP)SelectObject(uiDC, gameui);
                    StretchBlt(mem, 0, 0, 1450, 900, uiDC, 0, 0, 1040, 780, SRCCOPY);
                    SelectObject(uiDC, oldUIBitmap);
                    DeleteDC(uiDC);
					HBITMAP p1bitmap = ResourceManager::GetBitmap(BitmapID::Player1Moving);
					HBITMAP p2bitmap = ResourceManager::GetBitmap(BitmapID::Player2Moving);
					HDC p1DC = CreateCompatibleDC(mem);
					HDC p2DC = CreateCompatibleDC(mem);
					HBITMAP oldP1Bitmap = (HBITMAP)SelectObject(p1DC, p1bitmap);
					HBITMAP oldP2Bitmap = (HBITMAP)SelectObject(p2DC, p2bitmap);
					TransparentBlt(mem, 175, 150, 80, 50, p1DC, 0, 0, 50, 40, RGB(255, 0, 255));
					TransparentBlt(mem, 1195, 150, 80, 50, p2DC, 0, 0, 50, 40, RGB(255, 0, 255));
					SelectObject(p1DC, oldP1Bitmap);
					SelectObject(p2DC, oldP2Bitmap);
					DeleteDC(p1DC);
					DeleteDC(p2DC);
                    //플레이어 아이템 출력
					HBITMAP ItemPowerBitmap = ResourceManager::GetBitmap(BitmapID::ItemPower);
					HBITMAP ItemBombCountBitmap = ResourceManager::GetBitmap(BitmapID::ItemBombCount);
					HBITMAP ItemSpeedBitmap = ResourceManager::GetBitmap(BitmapID::ItemSpeed);
					HDC ItemPowerDC = CreateCompatibleDC(mem);
					HDC ItemBombCountDC = CreateCompatibleDC(mem);
					HDC ItemSpeedDC = CreateCompatibleDC(mem);
					HBITMAP oldItemPowerBitmap = (HBITMAP)SelectObject(ItemPowerDC, ItemPowerBitmap);
					HBITMAP oldItemBombCountBitmap = (HBITMAP)SelectObject(ItemBombCountDC, ItemBombCountBitmap);
                    HBITMAP oldItemSpeedBitmap = (HBITMAP)SelectObject(ItemSpeedDC, ItemSpeedBitmap);
					TransparentBlt(mem, 50, 700, 40, 40, ItemPowerDC, 0, 0, 38, 38, RGB(255, 0, 255));
					TransparentBlt(mem, 1200, 700, 40, 40, ItemPowerDC, 0, 0, 38, 38, RGB(255, 0, 255));
					TransparentBlt(mem, 50, 740, 40, 40, ItemBombCountDC, 0, 0, 38, 38, RGB(255, 0, 255));
					TransparentBlt(mem, 1200, 740, 40, 40, ItemBombCountDC, 0, 0, 38, 38, RGB(255, 0, 255));
					TransparentBlt(mem, 50, 780, 40, 40, ItemSpeedDC, 0, 0, 38, 38, RGB(255, 0, 255));
					TransparentBlt(mem, 1200, 780, 40, 40, ItemSpeedDC, 0, 0, 38, 38, RGB(255, 0, 255));
					//플레이어 아이템 개수 출력
					DrawOutlinedText(mem, 100, 700, std::to_wstring(p1_current_item[0]).c_str());
					DrawOutlinedText(mem, 1250, 700, std::to_wstring(p2_current_item[0]).c_str());
					DrawOutlinedText(mem, 100, 740, std::to_wstring(p1_current_item[1]).c_str());
					DrawOutlinedText(mem, 1250, 740, std::to_wstring(p2_current_item[1]).c_str());
					DrawOutlinedText(mem, 100, 780, std::to_wstring(p1_current_item[2]).c_str());
					DrawOutlinedText(mem, 1250, 780, std::to_wstring(p2_current_item[2]).c_str());

					SelectObject(ItemPowerDC, oldItemPowerBitmap);
					SelectObject(ItemBombCountDC, oldItemBombCountBitmap);
					SelectObject(ItemSpeedDC, oldItemSpeedBitmap);
					DeleteDC(ItemPowerDC);
					DeleteDC(ItemBombCountDC);
					DeleteDC(ItemSpeedDC);
                    if (selected_stage == 1) {
                        draw_tile_forest(mem);
                        draw_Bomb(mem, g_hInst, p1bombs.data(), static_cast<int>(p1bombs.size()), board);
                        draw_Bomb(mem, g_hInst, p2bombs.data(), static_cast<int>(p2bombs.size()), board);
                        DrawGrid_Forest(mem, g_hInst, board, displayP1, displayP2);
                        //p1.Draw_Player(mem, &p1, RGB(255, 0, 255));
                        //p2.Draw_Player(mem, &p2, RGB(0, 255, 255));
                       


                        HBITMAP appleboxBitmap = ResourceManager::GetBitmap(BitmapID::ForestAppleBox);
                        HDC appleboxDC = CreateCompatibleDC(hdc);
                        HBITMAP oldAppleboxBitmap = (HBITMAP)SelectObject(appleboxDC, appleboxBitmap);
                        TransparentBlt(mem, 50, 260, 64, 64, appleboxDC, 0, 0, 64, 64, RGB(255, 0, 255));
                        TransparentBlt(mem, 1200, 260, 64, 64, appleboxDC, 0, 0, 64, 64, RGB(255, 0, 255));

                        HBITMAP applexBitmap = ResourceManager::GetBitmap(BitmapID::ForestApple);
                        HDC applexDC = CreateCompatibleDC(hdc);
                        HBITMAP oldApplexBitmap = (HBITMAP)SelectObject(applexDC, applexBitmap);
                        TransparentBlt(mem, 50, 220, 64, 64, applexDC, 0, 0, 40, 40, RGB(255, 0, 255));
                        TransparentBlt(mem, 1200, 220, 64, 64, applexDC, 0, 0, 40, 40, RGB(255, 0, 255));
                        //임시로 플레이어 사과 출력
                        int tempapple = p1.GetCurrentApple();
                        int tempapple2 = p2.GetCurrentApple();
                        DrawOutlinedText(mem, 125, 220, L" : ");
                        DrawOutlinedText(mem, 1280, 220, L" : ");
                        DrawOutlinedText(mem, 215, 220, std::to_wstring(tempapple).c_str());
                        DrawOutlinedText(mem, 1370, 220, std::to_wstring(tempapple2).c_str());
                        DrawOutlinedText(mem, 125, 270, L" : ");
                        DrawOutlinedText(mem, 1280, 270, L" : ");
                        DrawOutlinedText(mem, 215, 270, std::to_wstring(p1Applebox).c_str());
                        DrawOutlinedText(mem, 1370, 270, std::to_wstring(p2Applebox).c_str());


                        SelectObject(appleboxDC, oldAppleboxBitmap);
                        SelectObject(applexDC, oldApplexBitmap);
                        
                      
                        
                        DeleteDC(appleboxDC);
                        DeleteDC(applexDC);
                    }
					else if (selected_stage == 2) {
						// 다른 스테이지 처리
                        draw_tile_city(mem);
                        draw_Bomb(mem, g_hInst, p1bombs.data(), static_cast<int>(p1bombs.size()), board);
                        draw_Bomb(mem, g_hInst, p2bombs.data(), static_cast<int>(p2bombs.size()), board);
						DrawGrid_City(mem, g_hInst, board, displayP1, displayP2, train, onlineConnection != nullptr);

                        //플레이어 시간 출력
						HBITMAP timeBitmap = ResourceManager::GetBitmap(BitmapID::CityClock);
						HDC timeDC = CreateCompatibleDC(mem);
						HBITMAP oldTimeBitmap = (HBITMAP)SelectObject(timeDC, timeBitmap);
						TransparentBlt(mem, 100, 250, 40, 46, timeDC, 0, 0, 40, 46, RGB(255, 0, 255));
						TransparentBlt(mem, 1255, 250, 40, 46, timeDC, 0, 0, 40, 46, RGB(255, 0, 255));
						DrawOutlinedText(mem, 155, 250, std::to_wstring(p1currentTime).c_str());
						DrawOutlinedText(mem, 1310, 250, std::to_wstring(p2currentTime).c_str());
						SelectObject(timeDC, oldTimeBitmap);
						DeleteDC(timeDC);

					}
					else if (selected_stage == 3) {
						// 다른 스테이지 처리
                        draw_tile_ice(mem);
                        draw_Bomb(mem, g_hInst, p1bombs.data(), static_cast<int>(p1bombs.size()), board);
                        draw_Bomb(mem, g_hInst, p2bombs.data(), static_cast<int>(p2bombs.size()), board);
						DrawGrid_Ice(mem, g_hInst, board, displayP1, displayP2);
                        wchar_t positionText[50];
                        swprintf(positionText, 50, L"Y: %d, X: %d", p1.GetY(), p1.GetX());

                        //플레이어 하트 출력
						HBITMAP heartBitmap = ResourceManager::GetBitmap(BitmapID::Heart);
						HDC heartDC = CreateCompatibleDC(mem);
						HBITMAP oldHeartBitmap = (HBITMAP)SelectObject(heartDC, heartBitmap);
						for (int i = 0; i < p1CurrentHeart; ++i) {
							TransparentBlt(mem, 10 + i * 90, 250, 80, 64, heartDC, 0, 0, 80, 64, RGB(255, 0, 255));
						}
						for (int i = 0; i < p2CurrentHeart; ++i) {
							TransparentBlt(mem, 1170 + i * 90, 250, 80, 64, heartDC, 0, 0, 80, 64, RGB(255, 0, 255));
						}
						SelectObject(heartDC, oldHeartBitmap);
						
						DeleteDC(heartDC);
					}
                    //화면 프레임 출력
                   // std::wstring fpsText = L"FPS: " + std::to_wstring(currentFPS);
                   // DrawOutlinedText(mem, 10, 10, fpsText.c_str());  

					
					
				}
            
            
            }
           
            if (game_end) {
				
                DrawDarkOverlay(mem, 1500, 900);
                HBITMAP gameEndBitmap = ResourceManager::GetBitmap(BitmapID::Game_end);
                HDC gameEndDC = CreateCompatibleDC(mem);
                HBITMAP oldGameEndBitmap = (HBITMAP)SelectObject(gameEndDC, gameEndBitmap);
                RECT client{};
                GetClientRect(hWnd, &client);
                const int resultCenterX = (std::min)(client.right, 1500L) / 2;
                if (game_winner == static_cast<int>(IceResult::Draw)) {
                    DrawOutlinedText(mem, resultCenterX, 400, L"무승부", true);
                } else if (onlineConnection) {
                    constexpr int bannerWidth = 348, bannerHeight = 65;
                    const int sourceY = game_winner == onlinePlayerId ? bannerHeight : 0;
                    TransparentBlt(mem, resultCenterX - bannerWidth / 2, 400, bannerWidth, bannerHeight,
                        gameEndDC, 0, sourceY, bannerWidth, bannerHeight, RGB(255, 0, 255));
                } else if (game_winner == 1) {
					TransparentBlt(mem, 1100, 400, 348, 65, gameEndDC, 0, 0, 348, 65, RGB(255, 0, 255));
                    TransparentBlt(mem, 50, 400, 348, 65, gameEndDC, 0, 65, 348, 65, RGB(255, 0, 255));
				}
                else if (game_winner == 2) {
                    // 플레이어 2 승리 처리
                    TransparentBlt(mem, 50, 400, 348, 65, gameEndDC, 0, 0, 348, 65, RGB(255, 0, 255));
                    TransparentBlt(mem, 1100, 400, 348, 65, gameEndDC, 0, 65, 348, 65, RGB(255, 0, 255));
                }
              
                if (onlineConnection) {
                    DrawOutlinedText(mem, resultCenterX, 500, L"R : 재경기 동의", true);
                    const auto votes = std::wstring(rematchReady[0] ? L"P1 : 동의" : L"P1 : 대기") +
                        (rematchReady[1] ? L"    P2 : 동의" : L"    P2 : 대기");
                    DrawOutlinedText(mem, resultCenterX, 555, votes.c_str(), true);
                    if (rematchReady[onlinePlayerId - 1])
                        DrawOutlinedText(mem, resultCenterX, 610, L"상대방의 동의를 기다리는 중", true);
                } else
                    DrawOutlinedText(mem, 500, 600,L"다시 시작하려면 R을 누르시오 .");
                SelectObject(gameEndDC, oldGameEndBitmap);
                DeleteDC(gameEndDC);
            }
            const wchar_t* onlineNotice = nullptr;
            if (onlineConnection && onlineMatchId && resyncNotice != ManualResyncNotice::Hidden) {
                onlineNotice = resyncNotice == ManualResyncNotice::Pending ? L"게임 상태 동기화 중..." :
                    resyncNotice == ManualResyncNotice::Applied ? L"최신 게임 상태를 적용했습니다" :
                    L"상태 복구 응답 대기 시간이 초과되었습니다";
            } else if (onlineConnection && game_started && !onlineMatchId && peerLeftNotice) {
                onlineNotice = PeerLeaveText(peerLeaveReason);
            }
            if (onlineNotice) {
                RECT client{};
                GetClientRect(hWnd, &client);
                const int centerX = (std::min)(client.right, 1500L) / 2;
                DrawOutlinedText(mem, centerX, 18, onlineNotice, true);
            }
            BitBlt(hdc, 0, 0, 1500, 900, mem, 0, 0, SRCCOPY);
            SelectObject(mem, oldBmp);
            DeleteObject(bmp);
            
            DeleteDC(mem);
            EndPaint(hWnd, &ps);
        
        return 0;
    }
    case WM_DESTROY:
        KillTimer(hWnd, TIMER_ID);
        PlaySound(nullptr, nullptr, 0);
       
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProc(hWnd, msg, wParam, lParam);
}

