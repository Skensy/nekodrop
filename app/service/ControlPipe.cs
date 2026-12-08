// SPDX-License-Identifier: GPL-2.0-only
using System.IO.Pipes;
using System.Security.AccessControl;
using System.Security.Principal;
using System.Text;
using System.Text.Json.Nodes;

namespace NekoDrop.Service;

/// <summary>
/// \\.\pipe\nekodrop: one JSON object a line in each direction. Commands:
/// {"do":"status"}, {"do":"mode","mode":"concurrent|ondemand|off"},
/// {"do":"wake"}, {"do":"touch"}, {"do":"stop"}. Events: "state", "log".
/// The desktop app sends "client-open" on connect and "client-quit" on explicit Quit.
/// Interactive users and SYSTEM may connect; nothing from the network can.
/// </summary>
public sealed class ControlPipe(Supervisor sup)
{
    const string Name = "nekodrop";
    readonly List<StreamWriter> _clients = [];

    public async Task Run(CancellationToken ct)
    {
        sup.Changed += Broadcast;
        sup.Log += line => Broadcast(new JsonObject { ["event"] = "log", ["line"] = line });
        while (!ct.IsCancellationRequested)
        {
            var server = Create();
            try { await server.WaitForConnectionAsync(ct); }
            catch (OperationCanceledException) { server.Dispose(); break; }
            _ = Task.Run(() => ServeAndRelease(server, ct), ct);
        }
    }

    async Task ServeAndRelease(NamedPipeServerStream pipe, CancellationToken ct)
    {
        try { await Serve(pipe, ct); }
        finally { sup.SetPanelVisible(pipe, false); }
    }

    static NamedPipeServerStream Create()
    {
        var security = new PipeSecurity();
        security.AddAccessRule(new PipeAccessRule(new SecurityIdentifier(WellKnownSidType.InteractiveSid, null),
            PipeAccessRights.ReadWrite | PipeAccessRights.ReadPermissions, AccessControlType.Allow));
        security.AddAccessRule(new PipeAccessRule(new SecurityIdentifier(WellKnownSidType.LocalSystemSid, null),
            PipeAccessRights.FullControl, AccessControlType.Allow));
        security.AddAccessRule(new PipeAccessRule(new SecurityIdentifier(WellKnownSidType.NetworkSid, null),
            PipeAccessRights.FullControl, AccessControlType.Deny));
        return NamedPipeServerStreamAcl.Create(Name, PipeDirection.InOut, NamedPipeServerStream.MaxAllowedServerInstances,
            PipeTransmissionMode.Byte, PipeOptions.Asynchronous, 4096, 4096, security);
    }

    async Task Serve(NamedPipeServerStream pipe, CancellationToken ct)
    {
        using var _ = pipe;
        var reader = new StreamReader(pipe, Encoding.UTF8);
        var writer = new StreamWriter(pipe, new UTF8Encoding(false)) { AutoFlush = true };
        lock (_clients) _clients.Add(writer);
        try
        {
            await Send(writer, sup.Snapshot());
            while (!ct.IsCancellationRequested)
            {
                var line = await reader.ReadLineAsync(ct);
                if (line is null) break;
                JsonObject? cmd;
                try { cmd = JsonNode.Parse(line) as JsonObject; }
                catch (System.Text.Json.JsonException) { continue; }
                var verb = Text(cmd, "do");
                try
                {
                    switch (verb)
                    {
                        case "status": await Send(writer, sup.Snapshot()); break;
                        case "client-open": sup.ClientOpened(); break;
                        case "client-quit":
                            sup.ClientQuit();
                            await Send(writer, new JsonObject { ["event"] = "client-quit" });
                            break;
                        case "wake": sup.Wake(retry: Flag(cmd, "retry", false), fromBle: Flag(cmd, "fromBle", false)); break;
                        case "panel-visible": sup.SetPanelVisible(pipe, Flag(cmd, "on", false)); break;
                        case "touch": sup.Touch(); break;
                        case "transfer-done": sup.TransferDone(); break;
                        case "stop": sup.Stop("asked by the client", giveBack: true); break;
                        case "mode":
                            if (ParseMode(Text(cmd, "mode")) is { } m) sup.SetMode(m);
                            break;
                        case "fast-unlock": sup.SetFastUnlock(Flag(cmd, "on", false)); break;
                        case "coex-plan": sup.SetCoexPlan(Flag(cmd, "on", false)); break;
                        case "pin-channel": sup.SetPinChannel(Number(cmd, "channel") ?? 0); break;
                        case "high-throughput": sup.SetHighThroughput(Flag(cmd, "on", false)); break;
                        case "data-plane-accel": sup.SetDataPlaneAccel(Flag(cmd, "on", false)); break;
                        case "station-wifi6": sup.SetStationWifi6(Flag(cmd, "on", false)); break;
                        case "keep-windows-mac": sup.SetKeepWindowsMac(Flag(cmd, "on", true)); break;
                        case "quick-release-ondemand": sup.SetQuickReleaseOnDemand(Flag(cmd, "on", false)); break;
                        case "idle-seconds":
                            if (Number(cmd, "seconds") is { } secs) sup.SetIdleSeconds(secs);
                            break;
                        case "cards":
                        {
                            // For the manual choice: the PCI network controllers and the models a card can be run as.
                            var candidates = new JsonArray();
                            foreach (var c in Card.Candidates())
                                candidates.Add(new JsonObject { ["hw"] = c.HardwareId, ["name"] = c.Name, ["recognized"] = c.Recognized });
                            var models = new JsonArray();
                            foreach (var model in CardCatalog.ManualModels)
                                models.Add(new JsonObject { ["key"] = model.Key, ["name"] = model.Name, ["vendor"] = model.VendorId });
                            await Send(writer, new JsonObject { ["event"] = "cards", ["candidates"] = candidates, ["models"] = models });
                            break;
                        }
                        case "card-manual":
                        {
                            var why = sup.SetManualCard(Text(cmd, "hw") ?? "", Text(cmd, "model") ?? "");
                            await Send(writer, new JsonObject { ["event"] = "card-manual", ["error"] = why });
                            break;
                        }
                        case "wifi-scan": sup.WifiScan(Text(cmd, "ssid")); break;
                        case "wifi-connect":
                        {
                            var why = sup.WifiConnect(Text(cmd, "ssid") ?? "", Text(cmd, "password"),
                                                      MaybeFlag(cmd, "auto"), Flag(cmd, "hidden", false));
                            await Send(writer, new JsonObject { ["event"] = "wifi-connect", ["ssid"] = Text(cmd, "ssid"), ["error"] = why });
                            break;
                        }
                        case "wifi-disconnect": sup.WifiDisconnect(); break;
                        case "wifi-forget": sup.WifiForget(Text(cmd, "ssid") ?? ""); break;
                        case "wifi-auto": sup.WifiAuto(Text(cmd, "ssid") ?? "", Flag(cmd, "on", true)); break;
                    }
                }
                // A value of the wrong JSON type, or a failed settings save, ends this
                // command only: it used to end the client's whole connection. The
                // command's content is not logged (wifi-connect carries a password).
                catch (Exception e) when (e is not OperationCanceledException)
                {
                    sup.Say($"control pipe: \"{verb}\" failed: {e.GetType().Name}: {e.Message}");
                }
            }
        }
        catch (IOException) { }
        catch (OperationCanceledException) { }
        finally { lock (_clients) _clients.Remove(writer); }
    }

    /// <summary>Command values of the expected JSON type, else the fallback: a cast such as
    /// (bool?)node throws on a string, which used to drop the client's connection.</summary>
    internal static bool Flag(JsonObject? cmd, string key, bool fallback) => MaybeFlag(cmd, key) ?? fallback;
    internal static bool? MaybeFlag(JsonObject? cmd, string key) =>
        cmd?[key] is JsonValue v && v.TryGetValue<bool>(out var b) ? b : null;
    internal static int? Number(JsonObject? cmd, string key) =>
        cmd?[key] is JsonValue v && v.TryGetValue<int>(out var n) ? n : null;
    internal static string? Text(JsonObject? cmd, string key) =>
        cmd?[key] is JsonValue v && v.TryGetValue<string>(out var s) ? s : null;

    /// <summary>A mode the service knows, or null. Enum.TryParse alone also takes numbers
    /// ("7") and lists ("OnDemand,Off"): an undefined mode was saved to service.json, and
    /// with it neither the Concurrent nor the On-Demand paths ran, so an idle card was
    /// never given back to Windows.</summary>
    internal static NetMode? ParseMode(string? text) =>
        Enum.TryParse<NetMode>(text, true, out var mode) && Enum.IsDefined(mode) ? mode : null;

    /// <summary>One write at a time per client: a broadcast and a reply used to
    /// overlap on the same StreamWriter, which throws (Codex review #34).</summary>
    static readonly System.Runtime.CompilerServices.ConditionalWeakTable<StreamWriter, SemaphoreSlim> WriteLocks = new();

    static async Task Send(StreamWriter w, JsonObject o)
    {
        var gate = WriteLocks.GetValue(w, _ => new SemaphoreSlim(1, 1));
        // A client that stops reading is not waited for forever.
        if (!await gate.WaitAsync(TimeSpan.FromSeconds(5))) return;
        // The deadline covers the write too (round 2 #16): a client that stops
        // reading has its pipe closed instead of holding the lock.
        using var cts = new CancellationTokenSource(TimeSpan.FromSeconds(5));
        try { await w.WriteLineAsync(o.ToJsonString().AsMemory(), cts.Token); }
        catch (OperationCanceledException) { try { w.BaseStream.Dispose(); } catch (Exception) { } }
        catch (IOException) { }
        catch (ObjectDisposedException) { }
        catch (InvalidOperationException) { }
        finally { gate.Release(); }
    }

    void Broadcast(JsonObject o)
    {
        StreamWriter[] all;
        lock (_clients) all = [.. _clients];
        foreach (var w in all) _ = Send(w, (JsonObject)o.DeepClone());
    }
}
