// Compile with IntegrationTests.cs and BroadcastIntegrationTests.cs.
using System;
using System.Diagnostics;
using System.IO;
using System.Net.Sockets;
using System.Threading;

public static partial class NetworkIntegrationTests
{
    public static void RunLiveness(string directory)
    {
        using (App server = new App(Path.Combine(directory, "Server.exe"))) {
            server.Wait("Server listening");
            using (TcpClient first = Connect()) using (TcpClient second = Connect()) {
                NetworkStream a = first.GetStream(), b = second.GetStream();
                Send(a, 1, 0, 0, 1, 0, 20); Receive(a, 2); Receive(a, 3);
                Send(b, 1, 0, 0, 1, 0, 20); Receive(b, 2); Receive(b, 3); Receive(a, 3);
                byte[] players = BroadcastStart(a, b, 1);
                // Recovery request includes the tick received from SC_PLAYER_STATE.
                Send(b, 18, 1, players[0], players[1], players[2], players[3]);
                BroadcastFrame snapshot = BroadcastRead(b, Stopwatch.StartNew());
                Check(snapshot.Type == 19 && snapshot.Match == 1, "full-state recovery response");

                var stop = new ManualResetEvent(false);
                Exception senderError = null;
                var sender = new Thread(() => {
                    try {
                        do { Send(b, 22, 0); } while (!stop.WaitOne(2000));
                    } catch (Exception error) { senderError = error; }
                });
                sender.Start();
                bool reply = false, canceled = false, departed = false;
                var total = Stopwatch.StartNew();
                try {
                    while (total.ElapsedMilliseconds < 19000 && !departed) {
                        BroadcastFrame frame = BroadcastRead(b, Stopwatch.StartNew());
                        if (frame.Type == 23) {
                            Check(frame.Match == 0 && frame.Payload.Length == 0, "heartbeat reply");
                            reply = true;
                        } else if (frame.Type == 14) {
                            Check(frame.Match == 1 && frame.Payload.Length == 1 && frame.Payload[0] == 1,
                                  "match canceled after departure");
                            canceled = true;
                        } else if (frame.Type == 5) {
                            Check(frame.Match == 0 && frame.Payload.Length == 2 &&
                                  frame.Payload[0] == 1 && frame.Payload[1] == 3,
                                  "timeout reason sent to survivor");
                            departed = true;
                        } else Check(frame.Type == 3, "unexpected frame during liveness check");
                    }
                } finally {
                    stop.Set();
                    sender.Join();
                    stop.Dispose();
                }
                Check(senderError == null && reply && canceled && departed, "liveness test did not finish");
            }
            server.Stop();
        }
        Console.WriteLine("PASS: live heartbeat, recovery tick and opponent timeout reason");
    }
}
