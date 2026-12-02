// Compile together with IntegrationTests.cs to reuse its process/protocol helpers.
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Net.Sockets;
using System.Threading;

public static partial class NetworkIntegrationTests
{
    static BroadcastFrame ReadRecovery(NetworkStream stream, bool delayed) {
        Stopwatch deadline = Stopwatch.StartNew();
        for (;;) {
            BroadcastFrame frame = BroadcastRead(stream, deadline, delayed);
            Check(frame.Match == 1, "recovery match identity");
            if (frame.Type == 19) return frame;
            Check(frame.Type == 16 || frame.Type == 17 || frame.Type == 7 || frame.Type == 9,
                  "unexpected recovery stream packet");
        }
    }
    public static void RunRecovery(string directory) {
        using (App server = new App(Path.Combine(directory, "Server.exe"))) {
            server.Wait("Server listening");
            using (TcpClient first = Connect()) using (TcpClient second = Connect()) {
                NetworkStream a = first.GetStream(), b = second.GetStream();
                Send(a, 1, 0, 0, 1, 0, 20); Receive(a, 2); Receive(a, 3);
                Send(b, 1, 0, 0, 1, 0, 20); Receive(b, 2); Receive(b, 3); Receive(a, 3);
                Send(a, 15, 0, 1, 2); Receive(a, 3); Receive(b, 3);
                byte[] initialPositions = BroadcastStart(a, b, 1);
                // Both clients ask at nearly the same time; one does not read immediately.
                Thread t1 = new Thread(() => Send(a, 18, 1, 0, 0, 0, 0));
                Thread t2 = new Thread(() => Send(b, 18, 1, 0, 0, 0, 0));
                t1.Start(); t2.Start(); t1.Join(); t2.Join();
                BroadcastFrame firstState = ReadRecovery(a, false);
                Thread.Sleep(200);
                BroadcastFrame delayedState = ReadRecovery(b, true);
                foreach (BroadcastFrame frame in new[] { firstState, delayedState }) {
                    byte[] p = frame.Payload;
                    Check(p.Length > 31 + 18 + 10 && p[4] == 0, "full-state layout and playing phase");
                    int mapLength = (p[29] << 8) | p[30];
                    Check(p[31] == 2 && p.Length >= 31 + mapLength + 28, "City map included");
                    int playerOffset = 31 + mapLength;
                    for (int n = 4; n < 18; ++n)
                        Check(p[playerOffset + n] == initialPositions[n], "recovered player position");
                    int bombOffset = playerOffset + 18;
                    Check(p[bombOffset + 8] == 0 && p[bombOffset + 9] == 0, "initial Bomb list empty");
                }
                Check(Convert.ToBase64String(firstState.Payload, 5, 24) ==
                      Convert.ToBase64String(delayedState.Payload, 5, 24), "both pickup counts agree");
                // A real City Bomb hit must survive a full-state replacement.
                Send(a, 8, 1, Input(0, 1, true));
                Stopwatch hitDeadline = Stopwatch.StartNew();
                byte[] lastCity = null;
                bool bombHit = false;
                while (!bombHit) {
                    BroadcastFrame frame = BroadcastRead(a, hitDeadline);
                    if (frame.Type == 9) lastCity = frame.Payload;
                    if (frame.Type == 7 && frame.Payload.Length == 7 && frame.Payload[0] == 7 &&
                        frame.Payload[1] == 1 && frame.Payload[2] == 2) bombHit = true;
                }
                Check(lastCity != null, "City time update precedes hit event");
                Send(a, 18, 1, 0, 0, 0, 0);
                Stopwatch recoveryDeadline = Stopwatch.StartNew();
                BroadcastFrame afterHit;
                for (;;) {
                    afterHit = BroadcastRead(a, recoveryDeadline);
                    if (afterHit.Type == 9) lastCity = afterHit.Payload;
                    if (afterHit.Type == 19) break;
                }
                int cityMapLength = (afterHit.Payload[29] << 8) | afterHit.Payload[30];
                int cityOffset = 31 + cityMapLength - CityStatePacketSize;
                Check(lastCity.Length == CityStatePacketSize && cityOffset >= 31 &&
                      cityOffset + CityStatePacketSize <= afterHit.Payload.Length &&
                      Convert.ToBase64String(lastCity) ==
                      Convert.ToBase64String(afterHit.Payload, cityOffset, CityStatePacketSize),
                      "City time, train and falling items agree after hit and recovery");
                // A movement broadcast still arrives after the recovery responses.
                Send(a, 8, 1, Input(8, 2));
                Stopwatch timer = Stopwatch.StartNew();
                bool moved = false;
                while (!moved) {
                    BroadcastFrame frame = BroadcastRead(a, timer);
                    if (frame.Type == 16 && BroadcastWord(frame.Payload, 0) > BroadcastWord(initialPositions, 0)) moved = true;
                }
                Check(moved, "broadcast continues after recovery");
            }
            server.Stop();
        }
        Console.WriteLine("PASS: two live TCP clients, concurrent recovery, delayed read, City Bomb hit and subsequent Broadcast");
    }

    static byte[] ReadRematchFrame(NetworkStream stream, int type, uint match, bool emptyBombs = false) {
        var deadline = Stopwatch.StartNew();
        for (;;) {
            BroadcastFrame frame = BroadcastRead(stream, deadline);
            Check(frame.Match == match, "rematch stream match identity");
            if (frame.Type == type && (!emptyBombs || frame.Payload.Length == 10)) return frame.Payload;
            Check(frame.Type == 17 || frame.Type == 7 || frame.Type == 9, "unexpected packet during rematch");
        }
    }

    static byte RematchDirection(byte[] recovery, byte[] positions, byte obstacle) {
        const int side = 20, snapshotOffset = 31, boardOffset = snapshotOffset + 1, cellBytes = 4;
        Check(recovery.Length >= boardOffset + side * side * cellBytes && recovery[snapshotOffset] == 3,
              "expected an Ice board in the recovery snapshot");
        foreach (byte direction in new byte[] {8, 4, 1, 2}) {
            int x = positions[4] + (direction == 8 ? 1 : direction == 4 ? -1 : 0);
            int y = positions[5] + (direction == 2 ? 1 : direction == 1 ? -1 : 0);
            if (x >= 0 && x < side && y >= 0 && y < side &&
                recovery[boardOffset + (y * side + x) * cellBytes] == obstacle)
                return direction;
        }
        return 0;
    }

    public static void RunRematch(string directory) {
        using (App server = new App(Path.Combine(directory, "Server.exe"))) {
            server.Wait("Server listening");
            using (TcpClient first = Connect()) using (TcpClient second = Connect()) {
                NetworkStream a = first.GetStream(), b = second.GetStream();
                Send(a, 1, 0, 0, 1, 0, 20);
                Check(Receive(a, 2)[0] == 1, "rematch P1 slot");
                Receive(a, 3);
                Send(b, 1, 0, 0, 1, 0, 20);
                Check(Receive(b, 2)[0] == 2, "rematch P2 slot");
                Receive(b, 3); Receive(a, 3);
                Send(a, 15, 0, 1, 3); Receive(a, 3); Receive(b, 3);
                Send(a, 15, 0, 2, 6); Receive(a, 3); Receive(b, 3);
                Send(b, 15, 0, 2, 4); Receive(a, 3); Receive(b, 3);
                var initial = BroadcastStart(a, b, 1);
                Send(a, 20, 1); // While playing, must not produce a vote.
                for (int hearts = 2; hearts >= 0; --hearts) {
                    Send(a, 8, 1, Input(0, (uint)(3 - hearts), true));
                    foreach (NetworkStream peer in new[] {a, b}) {
                        var hit = ReadRematchFrame(peer, 9, 1);
                        Check(hit.Length == 3 && hit[0] == hearts && hit[1] == 3,
                              "Ice damage is authoritative before rematch");
                    }
                    if (hearts > 0)
                        foreach (NetworkStream peer in new[] {a, b}) ReadRematchFrame(peer, 17, 1, true);
                }
                foreach (NetworkStream peer in new[] {a, b})
                    Check(ReadRematchFrame(peer, 10, 1)[2] == 2, "P2 wins before voting");

                Send(b, 20, 1); Send(b, 20, 1);
                foreach (NetworkStream peer in new[] {a, b}) {
                    var votes = ReadRematchFrame(peer, 21, 1);
                    Check(votes.Length == 2 && votes[0] == 0 && votes[1] == 1, "P2-only consent on both sockets");
                }
                Send(b, 18, 1, 0, 0, 0, 0);
                var recovered = ReadRematchFrame(b, 19, 1);
                Check(recovered[4] == 1, "finished recovery between votes");
                Send(a, 20, 1);
                foreach (NetworkStream peer in new[] {a, b}) {
                    var votes = ReadRematchFrame(peer, 21, 1);
                    Check(votes[0] == 1 && votes[1] == 1, "recovery did not clear the first vote");
                    var cancel = ReadRematchFrame(peer, 14, 1);
                    Check(cancel.Length == 1 && cancel[0] == 4, "normal lobby return after both consent");
                    var room = Receive(peer, 3);
                    CheckRoomState(room, 2, 0, 0, 3, 6, 4, 1);
                }
                var restarted = BroadcastStart(a, b, 2);
                Check(Convert.ToBase64String(restarted) == Convert.ToBase64String(initial),
                      "same TCP streams start a second match with fresh Player positions and empty Bombs");
                Send(a, 20, 1);
                Send(a, 12, 1); // Delayed loading and recovery for the retired match.
                Send(a, 18, 1, 0, 0, 0, 0);
                Send(a, 8, 1, Input(8, uint.MaxValue, true));
                Send(a, 18, 2, 0, 0, 0, 0);
                var currentRecovery = Receive(a, 19, 2);
                Check(currentRecovery[4] == 0, "old requests cannot replace current recovery");
                byte direction = RematchDirection(currentRecovery, restarted, 0);
                uint sequence = 1;
                if (direction == 0) {
                    // Enclosed Ice spawns can open a breakable neighbor with a fresh Bomb.
                    direction = RematchDirection(currentRecovery, restarted, 1);
                    Check(direction != 0, "expected a route or a breakable block beside the Ice spawn");
                    Send(a, 8, 2, Input(0, sequence++, true));
                    foreach (NetworkStream peer in new[] {a, b}) ReadRematchFrame(peer, 17, 2, true);
                    Console.WriteLine("Rematch cleared a breakable block at an enclosed Ice spawn.");
                }
                Send(a, 8, 2, Input(direction, sequence));
                var moved = ReadSamePlayers(a, b, 2);
                Check(BroadcastWord(moved, 0) > BroadcastWord(restarted, 0) && moved[10] == direction &&
                      (moved[6] != restarted[4] || moved[7] != restarted[5]) && BroadcastWord(moved, 8) > 0,
                      "fresh movement accepted after old input");
            }
            server.Stop();
        }
        Console.WriteLine("PASS: same two TCP streams finish, vote, recover, return to lobby and start a fresh match");
    }

    sealed class BroadcastFrame {
        public int Type;
        public uint Match;
        public byte[] Payload;
    }
    // One absolute deadline per receive phase, including small reads and delays.
    // Small application reads do not imply TCP segmentation or partial server sends.
    static byte[] BroadcastExactly(NetworkStream stream, int length, Stopwatch timer,
                                    int chunk) {
        byte[] bytes = new byte[length];
        int offset = 0;
        while (offset < length) {
            int remaining = 7000 - (int)timer.ElapsedMilliseconds;
            Check(remaining > 0, "Broadcast receive phase exceeded seven seconds");
            stream.ReadTimeout = remaining;
            int got = stream.Read(bytes, offset, Math.Min(chunk, length - offset));
            Check(got > 0, "Broadcast unexpected EOF");
            offset += got;
        }
        return bytes;
    }
    static uint BroadcastWord(byte[] bytes, int offset) {
        return ((uint)bytes[offset] << 24) | ((uint)bytes[offset + 1] << 16) |
               ((uint)bytes[offset + 2] << 8) | bytes[offset + 3];
    }
    static BroadcastFrame BroadcastRead(NetworkStream stream, Stopwatch timer, bool delayed = false) {
        int chunk = delayed ? 3 : 1048576;
        byte[] header = BroadcastExactly(stream, 10, timer, chunk);
        uint size = BroadcastWord(header, 0);
        Check(size >= 10 && size <= 1048576, "Broadcast invalid frame length");
        var frame = new BroadcastFrame {
            Type = (header[4] << 8) | header[5], Match = BroadcastWord(header, 6),
            Payload = BroadcastExactly(stream, (int)size - 10, timer, chunk)
        };
        // Delay once per packet: Windows timer granularity must not multiply a
        // nominal 1 ms delay for every three-byte read into an artificial timeout.
        if (delayed) Thread.Sleep(5);
        return frame;
    }
    static void BroadcastSame(BroadcastFrame expected, BroadcastFrame actual) {
        Check(expected.Type == actual.Type && expected.Match == actual.Match &&
              Convert.ToBase64String(expected.Payload) == Convert.ToBase64String(actual.Payload),
              "Delayed TCP recipient lost, duplicated, reordered or corrupted a frame");
    }
    static byte[] BroadcastStart(NetworkStream a, NetworkStream b, uint match) {
        Send(a, 11, 0, 1); Receive(a, 3); Receive(b, 3);
        Send(b, 11, 0, 1); Receive(a, 3); Receive(b, 3);
        byte[] snapshot = Receive(a, 6, match);
        Check(Convert.ToBase64String(snapshot) == Convert.ToBase64String(Receive(b, 6, match)),
              "Broadcast initial snapshots differ");
        if (snapshot[0] == 3)
            foreach (NetworkStream peer in new[] {a, b}) {
                var ice = Receive(peer, 9, match);
                Check(ice.Length == 3 && ice[0] == 3 && ice[1] == 3 && ice[2] == 0, "initial Ice hearts");
            }
        Send(a, 12, match); Send(b, 12, match);
        Receive(a, 13, match); Receive(b, 13, match);
        return ReadSamePlayers(a, b, match); // Also consumes the initial empty Bomb frame.
    }
    static void BroadcastScenario(string directory, int slowId) {
        using (App server = new App(Path.Combine(directory, "Server.exe"))) {
            server.Wait("Server listening");
            using (TcpClient first = Connect())
            using (TcpClient second = Connect()) {
                NetworkStream a = first.GetStream(), b = second.GetStream();
                Send(a, 1, 0, 0, 1, 0, 20); Check(Receive(a, 2)[0] == 1, "first slot"); Receive(a, 3);
                Send(b, 1, 0, 0, 1, 0, 20); Check(Receive(b, 2)[0] == 2, "second slot");
                Receive(b, 3); Receive(a, 3);
                // Reuse the existing guaranteed City movement lane, independent of random obstacles.
                Send(a, 15, 0, 1, 2); Receive(a, 3); Receive(b, 3);
                byte[] initial = BroadcastStart(a, b, 1);
                Check(initial[4] == 8 && initial[5] == 5, "City P1 start");
                TcpClient slowClient = slowId == 1 ? first : second;
                NetworkStream slow = slowId == 1 ? a : b, healthy = slowId == 1 ? b : a;
                slowClient.ReceiveBufferSize = 4096;
                var recorded = new List<BroadcastFrame>();
                // Stop reading slow entirely while the healthy peer receives the complete lane traversal.
                Send(a, 8, 1, Input(8, 1));
                var timer = Stopwatch.StartNew();
                uint previousTick = BroadcastWord(initial, 0);
                for (;;) {
                    var frame = BroadcastRead(healthy, timer);
                    recorded.Add(frame);
                    if (frame.Type == 9) {
                        Check(frame.Match == 1 && frame.Payload.Length == CityStatePacketSize, "Expected City state");
                        continue;
                    }
                    Check(frame.Type == 16 && frame.Match == 1 && frame.Payload.Length == 18,
                          "Expected City movement Broadcast");
                    Check(BroadcastWord(frame.Payload, 0) > previousTick, "movement tick must increase");
                    previousTick = BroadcastWord(frame.Payload, 0);
                    if (frame.Payload[4] == 19) break;
                }
                Check(recorded.Count >= 2, "Need multiple updates while slow recipient is unread");
                Send(a, 8, 1, Input(0, 2));
                long pausedMs = timer.ElapsedMilliseconds;
                // Resume in small delayed reads; compare every frame, not just the final position.
                timer.Restart();
                foreach (var frame in recorded) BroadcastSame(frame, BroadcastRead(slow, timer, true));
                Console.WriteLine("PASS: slow slot " + slowId + " paused " + pausedMs +
                    " ms; healthy received " + recorded.Count + " updates; delayed bytes identical");

                // Re-enter the lane, observe an update, then abort the peer without graceful shutdown.
                Send(a, 8, 1, Input(4, 3));
                timer.Restart();
                BroadcastFrame moving;
                do { moving = BroadcastRead(healthy, timer); } while (moving.Type == 9);
                Check(moving.Type == 16 && moving.Match == 1 && moving.Payload[8] + moving.Payload[9] > 0,
                      "Reset scenario must start during active movement Broadcast");
                slowClient.Client.LingerState = new LingerOption(true, 0);
                slowClient.Close(); // Abortive TCP close (RST), not a claim about send syscall timing.
                bool canceled = false, peerLeft = false, roomSeen = false;
                timer.Restart();
                while (!roomSeen) {
                    var frame = BroadcastRead(healthy, timer);
                    if (frame.Type == 16) {
                        Check(!canceled && frame.Match == 1 && frame.Payload.Length == 18,
                              "Movement must precede match cancellation");
                    } else if (frame.Type == 9) {
                        Check(!canceled && frame.Match == 1 && frame.Payload.Length == CityStatePacketSize,
                              "City state must precede match cancellation");
                    } else if (frame.Type == 14) {
                        Check(!canceled && frame.Match == 1 && frame.Payload.Length == 1 && frame.Payload[0] == 1,
                              "Expected exactly one departure cancellation");
                        canceled = true;
                    } else if (frame.Type == 5) {
                        Check(canceled && !peerLeft && frame.Match == 0 && frame.Payload.Length == 2 &&
                              frame.Payload[0] == slowId, "Expected departed slot notification");
                        peerLeft = true;
                    } else {
                        Check(frame.Type == 3 && frame.Match == 0 && frame.Payload.Length == 7 &&
                              frame.Payload[0] == 1 && frame.Payload[1] == 0 && frame.Payload[2] == 0,
                              "Expected survivor lobby state");
                        roomSeen = peerLeft;
                    }
                }
                using (TcpClient replacement = Connect()) {
                    NetworkStream fresh = replacement.GetStream();
                    Send(fresh, 1, 0, 0, 1, 0, 20);
                    byte[] welcome = Receive(fresh, 2);
                    Check(welcome.Length == 1 && welcome[0] == slowId, "new connection must reuse free slot");
                    byte[] room = Receive(fresh, 3), peerRoom = Receive(healthy, 3);
                    Check(room.Length == 7 && room[0] == 2 && Convert.ToBase64String(room) ==
                          Convert.ToBase64String(peerRoom), "survivor and replacement room mismatch");
                    // Prove the survivor is still the same connection and both can start a new match.
                    NetworkStream p1 = slowId == 1 ? fresh : healthy, p2 = slowId == 1 ? healthy : fresh;
                    byte[] restarted = BroadcastStart(p1, p2, 2);
                    Check(restarted[4] == 8 && restarted[5] == 5 && restarted[11] == 11 &&
                          restarted[12] == 14 && restarted[8] == 0 && restarted[9] == 0 &&
                          restarted[15] == 0 && restarted[16] == 0, "fresh match positions/progress");
                    // Old-match input, including a high sequence and placement, must not
                    // mutate the new world or consume either player's fresh sequence.
                    Send(p1, 8, 1, Input(8, uint.MaxValue, true));
                    Send(p2, 8, 1, Input(4, uint.MaxValue, true));
                    Thread.Sleep(150);
                    CheckNoCityMovement(p1, p2, 2, "previous-match input produced state in the new match");
                    // The replacement itself sends gameplay input with a fresh sequence.
                    Send(fresh, 8, 2, Input(slowId == 1 ? (byte)8 : (byte)4, 1));
                    timer.Restart();
                    BroadcastFrame next;
                    do {
                        next = BroadcastRead(healthy, timer);
                        BroadcastSame(next, BroadcastRead(fresh, timer));
                    } while (next.Type == 9);
                    int progress = slowId == 1 ? 8 : 15;
                    Check(next.Type == 16 && next.Match == 2 && next.Payload.Length == 18 &&
                          next.Payload[progress] + next.Payload[progress + 1] > 0,
                          "replacement input must move its own player in the new match");
                    server.Stop();
                }
                Console.WriteLine("PASS: active-match TCP reset of slot " + slowId +
                    "; survivor retained; replacement handshake, match 2 and movement succeed");
            }
        }
    }
    public static void RunBroadcast(string directory, int repetitions = 3) {
        Check(repetitions > 0 && repetitions <= 20, "repetitions must be 1..20");
        for (int i = 0; i < repetitions; ++i) BroadcastScenario(directory, i % 2 + 1);
        Console.WriteLine("Broadcast TCP scenarios passed: " + repetitions +
            ". OS send saturation/partial-send/WSAEWOULDBLOCK occurrence is not instrumented or asserted.");
    }
}
