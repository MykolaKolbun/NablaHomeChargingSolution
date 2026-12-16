/**
 * Communicator.cs — OCPP 1.6J message handler
 *
 * This is the core of the OCPP server. It handles all messages exchanged
 * between the server and physical chargers over WebSocket.
 *
 * OCPP 1.6J message format (JSON array):
 *   CALL        [2, messageId, action, payload]   — request from charger or server
 *   CALLRESULT  [3, messageId, payload]            — successful response
 *   CALLERROR   [4, messageId, code, description, details] — error response
 *
 * Incoming CALL messages from chargers are handled by Handle* methods:
 *   HandleBootNotification      — charger registers itself on connect/restart
 *   HandleHeartbeat             — periodic keep-alive (every ~5 min)
 *   HandleStatusNotification    — charger reports connector status change
 *   HandleStartTransaction      — charger confirms a charging session has started
 *   HandleStopTransaction       — charger confirms a charging session has ended
 *   HandleMeterValueNotification — periodic energy/power readings during charging
 *
 * Outgoing CALL messages we send to chargers:
 *   SendStartCharging  → RemoteStartTransaction
 *   SendStopCharging   → RemoteStopTransaction
 *
 * Pending requests (_pendingRequests) maps messageId → TaskCompletionSource so
 * we can await CALLRESULT responses asynchronously without blocking the receive loop.
 *
 * Callbacks to EVChargingApi:
 *   PushStatusToApi          — fires on StatusNotification → EVChargingApi → SignalR → app
 *   PushTransactionStartedToApi — fires on StartTransaction → stores OCPP transactionId
 */

using Microsoft.EntityFrameworkCore;
using Newtonsoft.Json;
using Newtonsoft.Json.Linq;
using OCPP_RD.OCPP1._6_Models;
using OCPPServer.ChargerAdapters;
using OCPPServer.ChargingStationInterface;
using OCPPServer.Data;
using OCPPServer.DataBase.DBModels;
using OCPPServer.Tracing;
using System.Collections.Concurrent;
using System.Linq;
using System.Net.Http.Json;
using System.Net.WebSockets;
using System.Text;
using System.Text.Json.Nodes;

namespace OCPPServer.OCPP1._6_Models
{
    public class Communicator: ICommunicator
    {
        private readonly ITracingService _tracer;
        private readonly TimeSpan        _commandTimeout;
        private readonly TimeSpan        _authorizeTimeout;
        private readonly int             _meterValueSampleInterval;

        public Communicator(ITracingService tracer, IConfiguration config)
        {
            _tracer           = tracer;
            _commandTimeout   = TimeSpan.FromSeconds(config.GetValue("Ocpp:CommandTimeoutSeconds",   30));
            _authorizeTimeout = TimeSpan.FromSeconds(config.GetValue("Ocpp:AuthorizeTimeoutSeconds", 10));
            // Some chargers (Wallbox Copper SB: ~300 s) sample too rarely for a live UI.
            // Pushed to the charger after every BootNotification; 0 = leave the charger's value.
            _meterValueSampleInterval = config.GetValue("Ocpp:MeterValueSampleIntervalSeconds", 60);
        }

        /// <summary>
        /// Pending requests waiting for a response from the charging station.
        /// </summary>
        private static readonly ConcurrentDictionary<string, TaskCompletionSource<JObject>> _pendingRequests = new();

        // ── RabbitMQ event callbacks ───────────────────────────────────────────
        // All charger lifecycle events are now published to RabbitMQ instead of
        // calling EVChargingApi directly over HTTP. EVChargingApi's
        // RabbitMqConsumerService subscribes and pushes SignalR updates to the app.

        /// <summary>
        /// Publish a "charger offline" event when the charger's WebSocket closes.
        /// Called from Program.cs in the finally block of the WebSocket receive loop.
        /// </summary>
        public void PushDisconnect(string ocppId)
            => _ = RabbitMqPublisher.PublishStatusChangedAsync(
                ocppId, "Offline", connectorId: 0, isConnected: false);

        public async Task RouteOcppMessage(WebSocket socket, string connectorId, string json, ChargingDBContext db)
        {
            JArray message;
            try { message = JArray.Parse(json); }
            catch (Exception ex)
            {
                _tracer.Warning("OCPP", $"{connectorId}: failed to parse JSON — {ex.Message}");
                return;
            }

            int    messageType = message[0].Value<int>();
            string messageId   = message[1].Value<string>();

            // HANDLE RESPONSE (CALLRESULT / CALLERROR)
            if (messageType == OcppMessageType.CALLRESULT ||
                messageType == OcppMessageType.CALLERROR)
            {
                var typeLabel = messageType == OcppMessageType.CALLRESULT ? "CALLRESULT" : "CALLERROR";
                if (_pendingRequests.TryRemove(messageId, out var tcs))
                {
                    _tracer.Verbose("OCPP", $"[← {typeLabel}] {connectorId} msgId={messageId} matched", chargePointId: connectorId);
                    var payload = messageType == OcppMessageType.CALLRESULT
                        ? (JObject)message[2]
                        : new JObject
                        {
                            ["errorCode"]        = message[2],
                            ["errorDescription"] = message[3]
                        };
                    tcs.TrySetResult(payload);
                }
                else
                {
                    _tracer.Warning("OCPP", $"[← {typeLabel}] {connectorId} msgId={messageId} — no matching pending request (timed out?)", chargePointId: connectorId);
                }
                return;
            }

            if (messageType != OcppMessageType.CALL)
            {
                _tracer.Warning("OCPP", $"{connectorId}: unknown messageType={messageType}, ignoring");
                return;
            }

            string action       = message[2].Value<string>();
            JObject payloadCall = (JObject)message[3];
            _tracer.Verbose("OCPP", $"[← CALL] {connectorId}: action={action} payload={payloadCall}", chargePointId: connectorId);

            // Wrap in try/catch so a handler exception never crashes the WebSocket connection
            try
            {
                switch (action)
                {
                    case "BootNotification":
                        await HandleBootNotification(socket, messageId, payloadCall, connectorId, db);
                        break;

                    case "Heartbeat":
                        await HandleHeartbeat(socket, messageId, connectorId, db);
                        break;

                    case "StatusNotification":
                        await HandleStatusNotification(socket, messageId, payloadCall, connectorId, db);
                        break;

                    case "StartTransaction":
                        await HandleStartTransaction(socket, messageId, payloadCall, connectorId, db);
                        break;

                    case "StopTransaction":
                        await HandleStopTransaction(socket, messageId, payloadCall, connectorId, db);
                        break;

                    case "Authorize":
                        await HandleAuthorize(socket, messageId, payloadCall, connectorId);
                        break;

                    case "MeterValues":
                        await HandleMeterValueNotification(socket, messageId, payloadCall, connectorId, db);
                        break;

                    case "DiagnosticsStatusNotification":
                        await HandleDiagnosticsStatusNotification(socket, messageId, payloadCall, connectorId);
                        break;

                    case "DataTransfer":
                        await HandleDataTransfer(socket, messageId, payloadCall, connectorId);
                        break;

                    case "FirmwareStatusNotification":
                        await HandleFirmwareStatusNotification(socket, messageId, payloadCall, connectorId);
                        break;

                    default:
                        await SendCallError(socket, messageId, "NotSupported",
                            $"Action {action} not supported");
                        break;
                }
            }
            catch (Exception ex)
            {
                _tracer.Exception("OCPP", ex, $"{connectorId} handling {action}", chargePointId: connectorId);
                try { await SendCallError(socket, messageId, "InternalError", ex.Message); } catch { }
            }
        }

        public async Task HandleBootNotification(WebSocket socket, string messageId, JObject payload, string connectorId, ChargingDBContext db)
        {
            var req = payload.ToObject<BootNotificationRequest>();

            OcppTrace.Dbg("OCPP", $"BootNotification from {connectorId}: vendor={req.ChargePointVendor} model={req.ChargePointModel}");

            var existingConnector = await db.Plugs
                .FirstOrDefaultAsync(c => c.OcppId == connectorId);

            var negotiatedProtocol = ChargingStationConnections.GetProtocol(connectorId);

            if (existingConnector == null)
            {
                db.Plugs.Add(new Plug
                {
                    OcppId           = connectorId,
                    Vendor           = req.ChargePointVendor,
                    ChargePointModel = req.ChargePointModel,
                    ChargePointSN    = req.ChargePointSerialNumber ?? string.Empty,
                    FirmwareVersion  = req.FirmwareVersion,
                    SIMNr            = req.Iccid,
                    OcppVersion      = negotiatedProtocol,
                    Status           = Enumerators.ChargePointStatus.Available,
                    IsOnline         = true,
                    CreatedAt        = DateTime.UtcNow,
                    LastStatusUpdate = DateTime.UtcNow,
                    LastHeartbeatAt  = DateTime.UtcNow,
                });
            }
            else
            {
                // Only overwrite a field when the charger sends a non-empty value —
                // preserves admin-entered data if the charger omits optional fields.
                if (!string.IsNullOrEmpty(req.ChargePointVendor))
                    existingConnector.Vendor = req.ChargePointVendor;
                if (!string.IsNullOrEmpty(req.ChargePointModel))
                    existingConnector.ChargePointModel = req.ChargePointModel;
                if (!string.IsNullOrEmpty(req.ChargePointSerialNumber))
                    existingConnector.ChargePointSN = req.ChargePointSerialNumber;
                if (!string.IsNullOrEmpty(req.FirmwareVersion))
                    existingConnector.FirmwareVersion = req.FirmwareVersion;
                if (!string.IsNullOrEmpty(req.Iccid))
                    existingConnector.SIMNr = req.Iccid;

                existingConnector.OcppVersion      = negotiatedProtocol;
                existingConnector.Status           = Enumerators.ChargePointStatus.Available;
                existingConnector.IsOnline         = true;
                existingConnector.LastStatusUpdate = DateTime.UtcNow;
                existingConnector.LastHeartbeatAt  = DateTime.UtcNow;
            }

            await db.SaveChangesAsync();

            // Update vendor-specific adapter so subsequent meter/boot messages are parsed correctly.
            var state = ChargingStationConnections.Get(connectorId);
            if (state != null)
            {
                state.Adapter = ChargerAdapterFactory.Create(req.ChargePointVendor);
                state.Adapter.OnBootNotification(payload);
            }

            var responsePayload = new JObject
            {
                ["status"] = "Accepted",  ///TODO: implement logic for status
                ["currentTime"] = DateTime.UtcNow.ToString("o"),
                ["interval"] = 60
            };

            await SendCallResult(socket, messageId, responsePayload);

            // After Boot is accepted the charger takes CALLs. Not awaited here: this method runs
            // on the socket's receive loop, which must stay free to read the CALLRESULT.
            _ = AfterBootAsync(socket, connectorId);
        }

        /// <summary>
        /// Post-boot setup, then charger.booted so the backend can re-push state a reboot may
        /// have wiped (the current-limit profile). Best effort — never throws.
        /// </summary>
        private async Task AfterBootAsync(WebSocket socket, string stationId)
        {
            await Task.Delay(TimeSpan.FromSeconds(2));   // let the charger finish its boot sequence
            if (socket.State != WebSocketState.Open) return;

            if (_meterValueSampleInterval > 0)
                await ConfigureMeterSamplingAsync(socket, stationId);

            _ = RabbitMqPublisher.PublishBootedAsync(stationId);
        }

        /// <summary>ChangeConfiguration(MeterValueSampleInterval). Best effort — logged, never thrown.</summary>
        private async Task ConfigureMeterSamplingAsync(WebSocket socket, string stationId)
        {
            try
            {
                var result = await SendChangeConfiguration(socket, stationId,
                    "MeterValueSampleInterval", _meterValueSampleInterval.ToString());
                var status = result["status"]?.Value<string>() ?? "Unknown";   // Accepted | Rejected | RebootRequired | NotSupported
                _tracer.Info("OCPP", $"{stationId}: MeterValueSampleInterval={_meterValueSampleInterval}s → {status}");
            }
            catch (Exception ex)
            {
                _tracer.Warning("OCPP", $"{stationId}: ChangeConfiguration(MeterValueSampleInterval) failed: {ex.Message}",
                    chargePointId: stationId);
            }
        }

        public Task<JObject> SendChangeConfiguration(WebSocket socket, string stationId, string key, string value) =>
            SendCallAndWaitAsync(socket, "ChangeConfiguration", new JObject { ["key"] = key, ["value"] = value }, _commandTimeout);

        public async Task HandleHeartbeat(WebSocket socket, string messageId, string stationId, ChargingDBContext db)
        {
            OcppTrace.Dbg("OCPP", "Heartbeat received");

            var plug = await db.Plugs.FirstOrDefaultAsync(c => c.OcppId == stationId);
            if (plug != null)
            {
                plug.LastStatusUpdate = DateTime.UtcNow;
                plug.LastHeartbeatAt  = DateTime.UtcNow;
                plug.IsOnline         = true;
                await db.SaveChangesAsync();
            }

            var payload = new JObject
            {
                ["currentTime"] = DateTime.UtcNow.ToString("o")
            };

            await SendCallResult(socket, messageId, payload);  // ← was "messageId" (string literal)
        }

        public async Task HandleStatusNotification(WebSocket socket, string messageId, JObject payload, string stationId, ChargingDBContext db)
        {
            // Parse status as a plain string — avoids enum deserialization exceptions for
            // values the charger sends that we might not have in the enum yet.
            var connectorId = payload["connectorId"]?.Value<int>() ?? 0;
            var statusStr   = payload["status"]?.Value<string>() ?? "";
            var errorCode   = payload["errorCode"]?.Value<string>() ?? "";

            _tracer.Info("StatusNotification", $"{stationId} connectorId={connectorId} status={statusStr} errorCode={errorCode}",
                chargePointId: stationId);

            // connectorId=0 is the charger controller (station-wide status) — not a connector.
            if (connectorId == 0)
            {
                await SendCallResult(socket, messageId, new JObject());
                return;
            }

            await ConnectorStore.SetStatusAsync(db, stationId, connectorId, statusStr);

            // Plug.Status is the legacy single-connector view (admin REST): it mirrors connector 1.
            if (connectorId == 1)
            {
                var plug = await db.Plugs.FirstOrDefaultAsync(c => c.OcppId == stationId);
                if (plug != null)
                {
                    if (Enum.TryParse<Enumerators.ChargePointStatus>(statusStr, ignoreCase: true, out var parsedStatus))
                        plug.Status = parsedStatus;
                    else
                        _tracer.Warning("StatusNotification",
                            $"{stationId}: unknown ChargePointStatus '{statusStr}' — DB status not changed",
                            chargePointId: stationId);
                    plug.LastStatusUpdate = DateTime.UtcNow;
                    await db.SaveChangesAsync();
                }
            }

            // Include car ID (EVCC ID) of this connector when it goes to Preparing.
            var conn = ChargingStationConnections.GetConnector(stationId, connectorId);
            string? carId = null;
            if (conn != null)
            {
                conn.Status = statusStr;
                if (statusStr == "Preparing")
                    carId = conn.CarId;
                else if (statusStr == "Available")
                    conn.CarId = null;   // vehicle disconnected — clear for next session
            }

            _ = RabbitMqPublisher.PublishStatusChangedAsync(stationId, statusStr, connectorId, isConnected: true, carId);

            await SendCallResult(socket, messageId, new JObject());
        }

        public async Task HandleAuthorize(WebSocket socket, string messageId, JObject payload, string stationId)
        {
            var idTag = payload["idTag"]?.Value<string>() ?? "";
            OcppTrace.Dbg("OCPP", $"Authorize {stationId}: idTag={idTag}");

            // EVCC ID is signaled by the "VID:" prefix (ISO 15118 whitepaper convention).
            // For EVCC sessions: ask the backend and wait for its decision.
            // For regular RFID/app tokens: accept immediately — no backend round-trip needed.
            if (idTag.StartsWith("VID:", StringComparison.OrdinalIgnoreCase))
            {
                var carId = idTag[4..];
                // OCPP 1.6 Authorize has no connectorId: bind to the single Preparing connector if
                // that is unambiguous (Supernova sends Preparing ~6 s before Authorize), else on StartTransaction.
                var boundConnector = ChargingStationConnections.BindAuthorizedCar(stationId, carId);

                // Register the waiter BEFORE publishing: the backend can answer within the same
                // millisecond, and an answer that arrives before registration is dropped
                // (seen on Supernova 2026-11-05: Accepted logged, then "backend timeout").
                var tcs        = ChargingStationConnections.RegisterPendingAuthorize(stationId);
                var authStatus = "Rejected"; // fail closed — backend silence = reject

                _ = RabbitMqPublisher.PublishAuthorizeRequestedAsync(stationId, carId, boundConnector);

                using var cts = new CancellationTokenSource(_authorizeTimeout);
                try
                {
                    authStatus = await tcs.Task.WaitAsync(cts.Token);
                    _tracer.Info("Authorize", $"{stationId}: backend responded {authStatus}",
                        chargePointId: stationId);
                }
                catch (OperationCanceledException)
                {
                    ChargingStationConnections.CancelPendingAuthorize(stationId);
                    _tracer.Warning("Authorize", $"{stationId}: backend timeout — rejecting vehicle",
                        chargePointId: stationId);
                }

                await SendCallResult(socket, messageId, new JObject
                {
                    ["idTagInfo"] = new JObject { ["status"] = authStatus }
                });
            }
            else
            {
                // Regular RFID / app token — accept immediately
                await SendCallResult(socket, messageId, new JObject
                {
                    ["idTagInfo"] = new JObject { ["status"] = "Accepted" }
                });
            }
        }

        public async Task HandleStartTransaction(WebSocket socket, string messageId, JObject payload, string stationId, ChargingDBContext db)
        {
            var transactionId = ChargingStationConnections.NextTransactionId();
            var connectorId   = payload["connectorId"]?.Value<int?>() ?? 1;   // required in 1.6; 1 if a charger omits it
            if (connectorId <= 0) connectorId = 1;
            _tracer.Info("StartTransaction", $"{stationId}: connectorId={connectorId} transactionId={transactionId}",
                chargePointId: stationId, sessionId: transactionId);

            var meterStartRaw = payload["meterStart"]?.Value<decimal?>();
            var idTag = payload["idTag"]?.Value<string>() ?? "";

            var state = ChargingStationConnections.Get(stationId);
            var conn  = state?.Connector(connectorId);

            if (conn != null)
            {
                // EVCC ID: from this idTag (charger may skip Authorize), else the unbound Authorize one.
                if (idTag.StartsWith("VID:", StringComparison.OrdinalIgnoreCase))
                {
                    conn.CarId = idTag[4..];
                    if (state!.UnboundCarId == conn.CarId) state.UnboundCarId = null;
                    OcppTrace.Dbg("OCPP", $"CarId from StartTransaction for {stationId}#{connectorId}: {conn.CarId}");
                }
                else if (conn.CarId is null && state!.UnboundCarId is { } unbound)
                {
                    conn.CarId         = unbound;
                    state.UnboundCarId = null;
                }

                conn.LocalTxId        = transactionId;
                conn.MeterStartWh     = meterStartRaw;
                conn.MeterValueWh     = meterStartRaw;
                conn.LastMeterValueAt = null;
                conn.CurrentPowerKw   = null;
                conn.StateOfCharge    = null;
            }

            // Persist transaction + MeterStartWh per connector so they survive an OCPP server restart.
            await ConnectorStore.StartTransactionAsync(db, stationId, connectorId, transactionId, meterStartRaw);

            await SendCallResult(socket, messageId, new JObject
            {
                ["transactionId"] = transactionId,
                ["idTagInfo"]     = new JObject { ["status"] = "Accepted" }
            });

            ChargingStationConnections.CompletePendingStartTransaction(stationId, connectorId, transactionId);
            _ = RabbitMqPublisher.PublishTransactionStartedAsync(stationId, transactionId, meterStartRaw, connectorId);
        }

        public async Task HandleStopTransaction(WebSocket socket, string messageId, JObject payload, string stationId, ChargingDBContext db)
        {
            var stoppedTxId  = payload["transactionId"]?.Value<int?>() ?? 0;
            var meterStopRaw = payload["meterStop"]?.Value<decimal?>();
            var stopReason   = payload["reason"]?.Value<string>();   // optional in 1.6 (absent = Local)
            _tracer.Info("StopTransaction",
                $"{stationId}: txId={stoppedTxId} meterStop={meterStopRaw}",
                chargePointId: stationId, sessionId: stoppedTxId);

            // StopTransaction carries no connectorId — find the connector by transaction,
            // in memory or (after a server restart) in the DB.
            var conn = ChargingStationConnections.Get(stationId)?.ByTransaction(stoppedTxId);
            var row  = await ConnectorStore.FindByTransactionAsync(db, stationId, stoppedTxId);
            int? connectorId       = conn?.ConnectorId ?? row?.ConnectorId;
            var  meterStartForStop = conn?.MeterStartWh ?? row?.MeterStartWh;

            if (meterStopRaw.HasValue)
            {
                var consumed = meterStartForStop.HasValue
                    ? $"{(meterStopRaw.Value - meterStartForStop.Value) / 1000m:F3} kWh consumed"
                    : "no MeterStart on record";
                OcppTrace.Dbg("OCPP", $"MeterStop={meterStopRaw.Value} Wh for {stationId}#{connectorId?.ToString() ?? "?"} — {consumed}");
            }

            conn?.EndTransaction(meterStopRaw);
            if (row != null) await ConnectorStore.EndTransactionAsync(db, row);

            await SendCallResult(socket, messageId, new JObject
            {
                ["idTagInfo"] = new JObject { ["status"] = "Accepted" }
            });

            ChargingStationConnections.CompletePendingStopTransaction(stationId, stoppedTxId);

            if (meterStopRaw.HasValue)
                _ = RabbitMqPublisher.PublishTransactionStoppedAsync(
                    stationId, stoppedTxId, meterStopRaw.Value, meterStartForStop, stopReason, connectorId);
        }

        public async Task HandleMeterValueNotification(WebSocket socket, string messageId, JObject payload, string stationId, ChargingDBContext db)
        {
            OcppTrace.Msg("OCPP", $"MeterValues {stationId}: {payload}");

            var meterValues = payload["meterValue"] as JArray;
            if (meterValues == null)
            {
                _tracer.Warning("MeterValues", $"{stationId}: no meterValue array in payload",
                    chargePointId: stationId);
                await SendCallResult(socket, messageId, new JObject());
                return;
            }

            var state = ChargingStationConnections.Get(stationId);
            var readings = state?.Adapter.ParseMeterValues(meterValues)
                           ?? MeterValueParser.Parse(meterValues);

            if (!readings.EnergyWh.HasValue)
            {
                _tracer.Warning("MeterValues", $"{stationId}: no Energy measurand found in sampled values",
                    chargePointId: stationId);
                await SendCallResult(socket, messageId, new JObject());
                return;
            }

            // Each connector has its own meter (Supernova: two DC meters, different registers).
            // connectorId 0 = main meter of the whole station: not a session, nothing to publish.
            var connectorId = payload["connectorId"]?.Value<int?>() ?? 1;
            var txIdInMsg   = payload["transactionId"]?.Value<int?>();
            if (connectorId == 0)
            {
                OcppTrace.Dbg("OCPP", $"MeterValues {stationId}: connectorId 0 (station meter) — ignored");
                await SendCallResult(socket, messageId, new JObject());
                return;
            }
            var conn = state?.Connector(connectorId);

            // Restart recovery: if MeterStartWh / the transaction was lost from in-memory state
            // (OCPP server restart while a session was active), restore it from the DB.
            if (conn != null && !conn.MeterStartWh.HasValue)
            {
                var row = await db.PlugConnectors.AsNoTracking()
                    .FirstOrDefaultAsync(c => c.OcppId == stationId && c.ConnectorId == connectorId);
                if (row?.MeterStartWh.HasValue == true)
                {
                    conn.MeterStartWh = row.MeterStartWh;
                    conn.LocalTxId  ??= row.TransactionId ?? txIdInMsg;
                    OcppTrace.Dbg("OCPP",
                        $"MeterStart recovered from DB after restart: {row.MeterStartWh} Wh for {stationId}#{connectorId}");
                }
            }

            var now = DateTime.UtcNow;

            // Prefer power reported directly; fall back to ΔWh/Δh from previous reading of THIS connector
            double? currentPowerKw = readings.PowerKw;
            if (currentPowerKw == null && conn?.MeterValueWh.HasValue == true && conn.LastMeterValueAt.HasValue)
            {
                var deltaWh    = (double)(readings.EnergyWh.Value - conn.MeterValueWh.Value);
                var deltaHours = (now - conn.LastMeterValueAt.Value).TotalHours;
                if (deltaHours > 0 && deltaWh >= 0)
                    currentPowerKw = Math.Round(deltaWh / 1000.0 / deltaHours, 2);
            }

            if (conn != null)
            {
                conn.MeterValueWh     = readings.EnergyWh.Value;
                conn.LastMeterValueAt = now;
                conn.CurrentPowerKw   = currentPowerKw;
                if (readings.SoC.HasValue)
                    conn.StateOfCharge = readings.SoC;
            }

            OcppTrace.Dbg("OCPP", $"Meter {stationId}#{connectorId}: {readings.EnergyWh.Value} Wh, power={currentPowerKw} kW, SoC={readings.SoC} %");

            _ = RabbitMqPublisher.PublishMeterUpdatedAsync(
                stationId, readings.EnergyWh.Value, conn?.MeterStartWh, currentPowerKw, readings.SoC,
                connectorId, conn?.LocalTxId ?? txIdInMsg);

            await SendCallResult(socket, messageId, new JObject());
        }

        public async Task<JObject> SendStartCharging(WebSocket socket, string stationId, int connectorId, string idTag)
        {
            var payload = new JObject
            {
                ["connectorId"] = connectorId,
                ["idTag"] = idTag
            };

            return await SendCallAndWaitAsync(socket, "RemoteStartTransaction", payload, _commandTimeout);
        }

        public async Task<JObject> SendStopCharging(WebSocket socket, string stationId, int? transactionId = null)
        {
            if (transactionId is null)
            {
                _tracer.Warning("RemoteStop", $"{stationId}: RemoteStopTransaction skipped — transactionId is null",
                    chargePointId: stationId);
                return new JObject { ["status"] = "Rejected" };
            }

            _tracer.Verbose("OCPP", $"[→ OUT] {stationId}: sending RemoteStopTransaction transactionId={transactionId}", chargePointId: stationId);

            var payload = new JObject
            {
                ["transactionId"] = transactionId.Value
            };

            var response = await SendCallAndWaitAsync(
                socket,
                "RemoteStopTransaction",
                payload,
                _commandTimeout);

            return response;
        }

        public async Task SendCallResult(WebSocket socket, string messageId, JObject payload)
        {
            var response = new JArray
            {
                OcppMessageType.CALLRESULT,
                messageId,
                payload
            };
            await SendAsync(socket, response);
        }

        /// <summary>
        /// Sends a CALLERROR message through the WebSocket
        /// </summary>
        public async Task SendCallError(WebSocket socket, string messageId, string errorCode, string errorDescription)
        {
            var response = new JArray
            {
                OcppMessageType.CALLERROR,
                messageId,
                errorCode,
                errorDescription,
                new JObject()
            };

            await SendAsync(socket, response);
        }

        /// <summary>
        /// Help method to send a CALL message and wait for the response asynchronously
        /// </summary>
        public async Task<JObject> SendCallAndWaitAsync(WebSocket socket, string action, JObject payload, TimeSpan timeout)
        {
            var messageId = Guid.NewGuid().ToString();

            var tcs = new TaskCompletionSource<JObject>(
                TaskCreationOptions.RunContinuationsAsynchronously);

            _pendingRequests[messageId] = tcs;

            var call = new JArray
            {
                OcppMessageType.CALL,
                messageId,
                action,
                payload
            };

            await SendAsync(socket, call);

            using var cts = new CancellationTokenSource(timeout);
            using (cts.Token.Register(() =>
            {
                _pendingRequests.TryRemove(messageId, out _);
                tcs.TrySetCanceled();
            }))
            {
                return await tcs.Task;
            }
        }


        /// <summary>
        /// Sends a message through the WebSocket
        /// </summary>
        public async Task SendAsync(WebSocket socket, JArray message)
        {
            var json  = message.ToString(Formatting.None);
            var bytes = Encoding.UTF8.GetBytes(json);

            _tracer.Verbose("OCPP", $"[→ OUT] {FirmwareFiles.MaskKeys(json)}");

            await socket.SendAsync(
                bytes,
                WebSocketMessageType.Text,
                true,
                CancellationToken.None
            );
        }

        public async Task<JObject> SendTriggerMessage(WebSocket socket, string stationId, string requestedMessage, int? connectorId)
        {
            if (!Enum.TryParse<RequestedMessage>(requestedMessage, ignoreCase: true, out _))
                throw new ArgumentException($"Unknown requestedMessage: '{requestedMessage}'");

            var payload = new JObject { ["requestedMessage"] = requestedMessage };
            if (connectorId.HasValue)
                payload["connectorId"] = connectorId.Value;

            return await SendCallAndWaitAsync(socket, "TriggerMessage", payload, _commandTimeout);
        }

        public async Task<JObject> SendStatusNotificationRequest(WebSocket socket, string stationId, int? connectorId)
        {
            var payload = new JObject { ["requestedMessage"] = "StatusNotification" };
            if (connectorId.HasValue)
                payload["connectorId"] = connectorId.Value;

            return await SendCallAndWaitAsync(socket, "TriggerMessage", payload, _commandTimeout);
        }

        public async Task<JObject> SendGetDiagnostics(WebSocket socket, string stationId, GetDiagnosticsRequest request)
        {
            var payload = new JObject { ["location"] = request.Location };
            if (request.Retries.HasValue)       payload["retries"]       = request.Retries.Value;
            if (request.RetryInterval.HasValue) payload["retryInterval"] = request.RetryInterval.Value;
            if (request.StartTime.HasValue)     payload["startTime"]     = request.StartTime.Value.ToString("o");
            if (request.StopTime.HasValue)      payload["stopTime"]      = request.StopTime.Value.ToString("o");

            return await SendCallAndWaitAsync(socket, "GetDiagnostics", payload, _commandTimeout);
        }

        public async Task HandleDiagnosticsStatusNotification(WebSocket socket, string messageId, JObject payload, string stationId)
        {
            var statusStr = payload["status"]?.Value<string>() ?? "";
            OcppTrace.Msg("OCPP", $"DiagnosticsStatusNotification {stationId}: status={statusStr}");

            await SendCallResult(socket, messageId, new JObject());

            _ = RabbitMqPublisher.PublishDiagnosticsStatusAsync(stationId, statusStr);
        }

        /// <summary>
        /// Progress of an UpdateFirmware (Downloading, Downloaded, Installing, Installed, *Failed, Idle).
        /// OCPP 1.6: answer with an empty CALLRESULT. Logged only (Info, so it is persisted in the traces).
        /// </summary>
        public async Task HandleFirmwareStatusNotification(WebSocket socket, string messageId, JObject payload, string stationId)
        {
            var statusStr = payload["status"]?.Value<string>() ?? "";
            _tracer.Info("Firmware", $"{stationId}: FirmwareStatusNotification status={statusStr}", chargePointId: stationId);
            await SendCallResult(socket, messageId, new JObject());
        }

        /// <summary>
        /// Charger-initiated DataTransfer. OCPP 1.6 expects a CALLRESULT with a status, never a CALLERROR.
        /// Wallbox (case 01213780): "VehicleID" ({"VehicleID":"VID:…","connectorId":N}) must be answered
        /// Accepted, otherwise the charger retransmits it every ~20 s. Nothing acts on the VID here yet.
        /// </summary>
        public async Task HandleDataTransfer(WebSocket socket, string messageId, JObject payload, string stationId)
        {
            var vendorId = payload["vendorId"]?.Value<string>() ?? "";
            var dtMessageId = payload["messageId"]?.Value<string>() ?? "";
            OcppTrace.Msg("OCPP", $"DataTransfer {stationId}: vendorId={vendorId} messageId={dtMessageId}");

            string status;
            if (dtMessageId == "VehicleID")
                status = "Accepted";
            else if (vendorId == "Nabla" && dtMessageId == "StmFirmware")
            {
                // DIY station: firmware version of its STM32 CP board (ESP reports it after boot / after flashing the STM)
                _tracer.Info("Firmware", $"{stationId}: STM firmware {payload["data"]?.ToString()}", chargePointId: stationId);
                status = "Accepted";
            }
            else if (vendorId == "Nabla" && dtMessageId == "GovEvent")
            {
                // DIY station: its voltage-sag governor acted (pause / resume / drop / up) — Info, so it is persisted
                _tracer.Info("Governor", $"{stationId}: {payload["data"]?.ToString()}", chargePointId: stationId);
                status = "Accepted";
            }
            else if (vendorId.Replace(" ", "").Contains("wallbox", StringComparison.OrdinalIgnoreCase))
                status = "UnknownMessageId";   // Supernova sends vendorId "Wall Box Chargers"
            else
                status = "UnknownVendorId";

            await SendCallResult(socket, messageId, new JObject { ["status"] = status });
        }
    }
}
