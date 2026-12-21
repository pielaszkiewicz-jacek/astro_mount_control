using System;
using System.Collections;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Reflection;
using System.Runtime.InteropServices;
using System.Text;
using System.Windows.Forms;
using ASCOM.DeviceInterface;
using Google.Protobuf.WellKnownTypes;
using Microsoft.Win32;

//
// ASCOM Telescope Driver for AstroMountController
//
// Faza 2a: Podstawowe sterowanie montażem
//   - Connected / Disconnected
//   - SlewToCoordinatesAsync / SlewToTargetAsync
//   - AbortSlew / Stop
//   - Park / Unpark
//   - RightAscension / Declination (from StateCache)
//   - Slewing, Tracking
//   - SideOfPier
//   - SiteLatitude / SiteLongitude / SiteElevation
//   - PulseGuide
//   - SyncToCoordinates
//
// Kolejne fazy dodadzą: MoveAxis, TrackingRate, ephemeris tracking, itd.
//

namespace AstroMount
{
    /// <summary>
    /// ASCOM Telescope driver for the AstroMountController gRPC service.
    /// Implements ITelescopeV3 interface.
    /// 
    /// Connects to the controller via gRPC (typically on a Raspberry Pi)
    /// and translates ASCOM method calls to gRPC RPCs.
    /// 
    /// Connection string format: "host=192.168.1.100;port=50051"
    /// </summary>
    [
        ComVisible(true),
        Guid("A1B2C3D4-E5F6-7890-ABCD-EF1234567890"),
        ClassInterface(ClassInterfaceType.None),
        ProgId("AstroMount.Telescope")
    ]
    public class AstroMountTelescope : ITelescopeV3, IDisposable
    {
        // ============================================
        // Internal state
        // ============================================

        private GrpcClient _grpc;
        private StateCache _cache;
        private readonly ConversionHelper _conv;
        private string _host = "localhost";
        private int _port = 50051;
        private bool _useSsl;
        private MountType _mountType = MountType.Equatorial;
        private bool _disposed;

        // ASCOM target properties
        private double _targetRa;
        private double _targetDec;

        // Tracking state
        private bool _trackingRequested;

        // Guiding constants.
        //
        // ASCOM's GuideRateRightAscension / GuideRateDeclination are expressed in
        // DEGREES PER SECOND (native ASCOM units), NOT in sidereal-rate multiples.
        // PHD2 validates the reported values against 0.1–1.2× sidereal
        // (Scope::ValidGuideRates in scope.cpp) and alerts
        // "The mount's ASCOM driver is reporting invalid guiding speed" when the
        // value is outside that range.  Returning 0.5 was read as 0.5°/s
        // (= 1800 arcsec/s ≈ 120× sidereal), which tripped that alert as soon as
        // PHD2 connected.  The mount guides at a fixed 0.5× sidereal
        // (7.52 arcsec/s = 0.002089°/s); expose exactly that in deg/s.
        private const double SiderealRateArcsecPerSec = 15.0410667;
        private const double GuideRateSiderealMultiple = 0.5;
        private const double GuideRateDegPerSec =
            GuideRateSiderealMultiple * SiderealRateArcsecPerSec / 3600.0;

        /// <summary>
        /// Create a new AstroMountTelescope driver.
        /// Does NOT connect automatically — call Connected = true to connect.
        /// </summary>
        public AstroMountTelescope()
        {
            LoadSettings();
            _grpc = new GrpcClient(_host, _port, _useSsl);
            _cache = new StateCache(_grpc, pollIntervalMs: 1000);
            _conv = new ConversionHelper();
        }

        private const string SettingsRegistryPath = @"Software\AstroMount\ASCOM";

        private void LoadSettings()
        {
            try
            {
                using (var key = Registry.CurrentUser.OpenSubKey(SettingsRegistryPath))
                {
                    if (key == null) return;
                    var host = key.GetValue("Host") as string;
                    if (!string.IsNullOrWhiteSpace(host)) _host = host.Trim();
                    var port = key.GetValue("Port");
                    if (port is int p && p >= 1 && p <= 65535) _port = p;
                    var ssl = key.GetValue("UseSsl");
                    if (ssl is int s) _useSsl = s != 0;
                }
            }
            catch
            {
                // Fall back to defaults when the registry is unavailable.
            }
        }

        private void SaveSettings()
        {
            try
            {
                using (var key = Registry.CurrentUser.CreateSubKey(SettingsRegistryPath))
                {
                    if (key == null) return;
                    key.SetValue("Host", _host ?? string.Empty, RegistryValueKind.String);
                    key.SetValue("Port", _port, RegistryValueKind.DWord);
                    key.SetValue("UseSsl", _useSsl ? 1 : 0, RegistryValueKind.DWord);
                }
            }
            catch
            {
                // Configuration is still applied for this process.
            }
        }

        /// <summary>
        /// COM/ASCOM hosts (Device Hub, NINA, ASCOM Diagnostics) do not always
        /// probe the driver directory for private dependencies.  Resolve
        /// Grpc.Core, Google.Protobuf, System.Memory and
        /// System.Runtime.CompilerServices.Unsafe from our own folder.
        /// </summary>
        static AstroMountTelescope()
        {
            AppDomain.CurrentDomain.AssemblyResolve += ResolveDriverDependency;
        }

        private static Assembly ResolveDriverDependency(object sender, ResolveEventArgs args)
        {
            try
            {
                var requested = new AssemblyName(args.Name);
                if (string.IsNullOrEmpty(requested.Name))
                    return null;

                string driverDir = Path.GetDirectoryName(
                    typeof(AstroMountTelescope).Assembly.Location);
                if (string.IsNullOrEmpty(driverDir))
                    return null;

                string candidate = Path.Combine(driverDir, requested.Name + ".dll");
                if (File.Exists(candidate))
                {
                    return Assembly.LoadFrom(candidate);
                }
            }
            catch
            {
                // Fall back to the host's default assembly resolution.
            }
            return null;
        }

        /// <summary>
        /// ASCOM setup model — a dedicated setup dialog (ActionSetup) is
        /// available; the connection string is also supported by the chooser.
        /// </summary>
        public int SetupDialogType => 2; // SetupDialogType.Setup

        /// <summary>
        /// Connection string: "host=192.168.1.100;port=50051" (port optional,
        /// "ssl=1"/"tls=1" optional). Parsed on set; the gRPC client is
        /// recreated for the new endpoint.
        /// </summary>
        public string ConnectionString
        {
            get => $"host={_host};port={_port}{( _useSsl ? ";ssl=1" : "" )}";
            set
            {
                ApplyConnectionString(value);
                SaveSettings();
                RecreateClient();
            }
        }

        /// <summary>
        /// Chooser action (ASCOM) — returns false because no chooser dialog is
        /// implemented; the connection string is applied on set.
        /// </summary>
        public bool ActionChoose(string dialogId) => false;

        /// <summary>
        /// Setup dialog action (ASCOM) — shows a Windows Forms dialog where the
        /// user configures the gRPC host/port/TLS and can test the connection.
        /// </summary>
        public void ActionSetup()
        {
            using (var dialog = new SetupDialog(_host, _port, _useSsl))
            {
                if (dialog.ShowDialog() == DialogResult.OK)
                {
                    _host = dialog.Host;
                    _port = dialog.Port;
                    _useSsl = dialog.UseSsl;
                    SaveSettings();
                    RecreateClient();
                }
            }
        }

        /// <summary>
        /// ASCOM standard setup entry point (ITelescopeV3.SetupDialog).
        /// </summary>
        public void SetupDialog()
        {
            ActionSetup();
        }

        /// <summary>
        /// Recreate the gRPC client and state cache for the current endpoint.
        /// </summary>
        private void RecreateClient()
        {
            _cache.Dispose();
            _grpc.Dispose();
            _grpc = new GrpcClient(_host, _port, _useSsl);
            _cache = new StateCache(_grpc, pollIntervalMs: 1000);
        }

        /// <summary>
        /// Parse a connection string of the form "host=...;port=..." into the
        /// internal host/port/ssl fields. Missing keys keep current values.
        /// </summary>
        private void ApplyConnectionString(string value)
        {
            if (string.IsNullOrWhiteSpace(value)) return;
            foreach (var part in value.Split(';'))
            {
                var kv = part.Split(new[] { '=' }, 2);
                if (kv.Length != 2) continue;
                var key = kv[0].Trim().ToLowerInvariant();
                var val = kv[1].Trim();
                if (key == "host" && val.Length > 0) _host = val;
                else if (key == "port" && int.TryParse(val, out var p)) _port = p;
                else if ((key == "ssl" || key == "tls")) _useSsl = val == "1" || val.ToLowerInvariant() == "true";
            }
        }

        // ============================================
        // ASCOM ITelescopeV3 Properties
        // ============================================

        /// <summary>
        /// ASCOM Device Name.
        /// </summary>
        public string Name => "AstroMount Telescope Controller";

        /// <summary>
        /// ASCOM Device Description.
        /// </summary>
        public string Description => "ASCOM Telescope Driver for AstroMountController gRPC service. " +
            "Connects to a mount controller running on a Raspberry Pi (or other Linux host) " +
            "via gRPC protocol. Supports equatorial and alt-az mounts with full slew, " +
            "tracking, park, and guide correction capabilities.";

        /// <summary>
        /// ASCOM Driver Version.
        /// </summary>
        public string DriverVersion => "2.0.0";

        /// <summary>
        /// ASCOM Interface Version (ITelescopeV3 = 3).
        /// </summary>
        public short InterfaceVersion => 3;

        /// <summary>
        /// ASCOM Driver Info.
        /// </summary>
        public string DriverInfo => Description;

        /// <summary>
        /// Connected state — creates or tears down the gRPC connection.
        /// </summary>
        public bool Connected
        {
            get => _grpc.IsConnected;
            set
            {
                if (value)
                {
                    _grpc.Connect();
                    // After connecting, read configuration to update mount type and location
                    try
                    {
                        var config = _grpc.GetConfiguration();
                        _mountType = config.MountType;
                        _siteLatitude = config.Latitude;
                        _siteLongitude = config.Longitude;
                        _siteElevation = config.Altitude;
                        _conv.SetLatitude(config.Latitude);
                    }
                    catch
                    {
                        // Non-fatal: use defaults
                    }
                }
                else
                {
                    _grpc.Disconnect();
                }
            }
        }

        // ============================================
        // Position properties (from cached state)
        // ============================================

        /// <summary>
        /// Current Right Ascension in hours.
        /// Reads from cached controller state (non-blocking).
        /// </summary>
        public double RightAscension
        {
            get
            {
                var state = _cache.GetState();
                if (state == null) return 0;

                var (raJNow, decJNow) = GetCurrentRaDec(state);
                var (raJ2000, _) = _conv.JNowToJ2000(raJNow, decJNow);
                return raJ2000;
            }
        }

        /// <summary>
        /// Current Declination in degrees.
        /// Reads from cached controller state (non-blocking).
        /// </summary>
        public double Declination
        {
            get
            {
                var state = _cache.GetState();
                if (state == null) return 0;

                var (raJNow, decJNow) = GetCurrentRaDec(state);
                var (_, decJ2000) = _conv.JNowToJ2000(raJNow, decJNow);
                return decJ2000;
            }
        }

        /// <summary>
        /// Target Right Ascension in hours (set by SlewToCoordinatesAsync or directly).
        /// </summary>
        public double TargetRightAscension
        {
            get => _targetRa;
            set => _targetRa = value;
        }

        /// <summary>
        /// Target Declination in degrees (set by SlewToCoordinatesAsync or directly).
        /// </summary>
        public double TargetDeclination
        {
            get => _targetDec;
            set => _targetDec = value;
        }

        // ============================================
        // State properties
        // ============================================

        /// <summary>
        /// Whether the mount is currently slewing.
        /// </summary>
        public bool Slewing
        {
            get
            {
                var status = _cache.GetMountStatus();
                return status == ControllerState.Types.MountStatus.Slewing;
            }
        }

        /// <summary>
        /// Whether the mount is currently tracking.
        /// Setting to true resumes tracking at the current position.
        /// Setting to false stops tracking.
        /// </summary>
        public bool Tracking
        {
            get
            {
                var status = _cache.GetMountStatus();
                return status == ControllerState.Types.MountStatus.Tracking;
            }
            set
            {
                if (value && !Tracking)
                {
                    // Track the CURRENT on-sky position, not the last Goto target.
                    // The controller works in the apparent (JNow) frame.
                    var state = _cache.GetState() ?? _grpc.GetState();
                    var (raJNow, decJNow) = GetCurrentRaDec(state);
                    var coords = new Coordinates
                    {
                        Ra = raJNow,
                        Dec = decJNow,
                        Epoch = 0.0,
                        TrackingMode = 0 // SIDEREAL
                    };
                    _grpc.TrackObject(coords);
                }
                else if (!value && Tracking)
                {
                    _grpc.Stop();
                }
            }
        }

        /// <summary>
        /// Side of pier (East=1, West=-1).
        /// </summary>
        public PierSide SideOfPier
        {
            get
            {
                var state = _cache.GetState();
                if (state == null) return PierSide.pierUnknown;

                // gRPC pier_side: 1 = East, -1 = West, 0 = unknown (mirrors INDI).
                if (state.PierSide > 0) return PierSide.pierEast;
                if (state.PierSide < 0) return PierSide.pierWest;
                return PierSide.pierUnknown;
            }
            set
            {
                // The controller determines the pier side from the mount model;
                // clients cannot command it.
                if (value != SideOfPier)
                    throw new NotSupportedException("Setting SideOfPier is not supported");
            }
        }

        // ============================================
        // Location properties
        // ============================================

        private double _siteLatitude;
        private double _siteLongitude;
        private double _siteElevation;

        /// <summary>
        /// Site latitude in degrees (positive North).
        /// </summary>
        public double SiteLatitude
        {
            get
            {
                try { return _grpc.GetConfiguration().Latitude; }
                catch { return _siteLatitude; }
            }
            set
            {
                _siteLatitude = value;
                try
                {
                    var config = _grpc.GetConfiguration();
                    config.Latitude = value;
                    _grpc.UpdateConfiguration(config);
                    _conv.SetLatitude(value);
                }
                catch { /* will retry on next set */ }
            }
        }

        /// <summary>
        /// Site longitude in degrees (positive East).
        /// </summary>
        public double SiteLongitude
        {
            get
            {
                try { return _grpc.GetConfiguration().Longitude; }
                catch { return _siteLongitude; }
            }
            set
            {
                _siteLongitude = value;
                try
                {
                    var config = _grpc.GetConfiguration();
                    config.Longitude = value;
                    _grpc.UpdateConfiguration(config);
                }
                catch { /* will retry on next set */ }
            }
        }

        /// <summary>
        /// Site elevation in meters.
        /// </summary>
        public double SiteElevation
        {
            get
            {
                try { return _grpc.GetConfiguration().Altitude; }
                catch { return _siteElevation; }
            }
            set
            {
                _siteElevation = value;
                try
                {
                    var config = _grpc.GetConfiguration();
                    config.Altitude = value;
                    _grpc.UpdateConfiguration(config);
                }
                catch { /* will retry on next set */ }
            }
        }

        // ============================================
        // ASCOM ITelescopeV3 Methods
        // ============================================

        /// <summary>
        /// Slew to the specified equatorial coordinates (RA/Dec J2000) and stop.
        /// ASCOM: SlewToCoordinatesAsync — non-blocking slew.
        /// </summary>
        public void SlewToCoordinatesAsync(double raHours, double decDegrees)
        {
            EnsureConnected();

            // ASCOM supplies J2000 coordinates. The controller's slew/track
            // pipeline works in the apparent (JNow) frame and does NOT apply
            // precession itself, so precess before sending (mirrors the INDI
            // driver passing JNow through unchanged).
            _targetRa = raHours;
            _targetDec = decDegrees;

            var (raNow, decNow) = _conv.J2000ToJNow(raHours, decDegrees);
            var coords = new Coordinates
            {
                Ra = raNow,
                Dec = decNow,
                Epoch = 0.0
            };

            _grpc.SlewToCoordinates(coords);
        }

        /// <summary>
        /// Slew to the current TargetRightAscension and TargetDeclination.
        /// </summary>
        public void SlewToTargetAsync()
        {
            SlewToCoordinatesAsync(_targetRa, _targetDec);
        }

        /// <summary>
        /// Abort the current slew operation (emergency stop).
        /// </summary>
        public void AbortSlew()
        {
            EnsureConnected();
            _grpc.Stop();
        }

        /// <summary>
        /// Park the mount at the configured park position.
        /// </summary>
        public void Park()
        {
            EnsureConnected();
            _grpc.Park();
        }

        /// <summary>
        /// Unpark the mount (wake from park).
        /// </summary>
        public void Unpark()
        {
            EnsureConnected();
            _grpc.Unpark();
        }

        /// <summary>
        /// Send a guide pulse to the mount.
        /// </summary>
        public void PulseGuide(GuideDirections direction, int durationMs)
        {
            EnsureConnected();

            // Convert guide direction and duration to RA/Dec corrections
            // The controller expects corrections in arcseconds.
            // We approximate: at sidereal rate, 15 arcsec/sec = 1 second of RA
            // For a typical guide rate of 0.5x sidereal: 7.5 arcsec/sec
            double guideRateArcsecPerSec =
                GuideRateSiderealMultiple * SiderealRateArcsecPerSec; // 0.5x sidereal (arcsec/s)

            double raCorrection = 0, decCorrection = 0;
            double correctionArcsec = guideRateArcsecPerSec * durationMs / 1000.0;

            switch (direction)
            {
                case GuideDirections.guideNorth:
                    decCorrection = correctionArcsec;
                    break;
                case GuideDirections.guideSouth:
                    decCorrection = -correctionArcsec;
                    break;
                case GuideDirections.guideEast:
                    raCorrection = correctionArcsec;
                    break;
                case GuideDirections.guideWest:
                    raCorrection = -correctionArcsec;
                    break;
            }

            _grpc.Stub.SendGuiderCorrection(new GuiderCorrection
            {
                RaCorrection = raCorrection,
                DecCorrection = decCorrection
            });
        }

        /// <summary>
        /// Synchronize the controller's position to the given coordinates.
        /// Adds a bootstrap measurement and triggers immediate recalibration.
        /// </summary>
        public void SyncToCoordinates(double raHours, double decDegrees)
        {
            EnsureConnected();

            var state = _cache.GetState() ?? _grpc.GetState();

            // The server treats MountPosition.axis1/axis2 as TELESCOPE degrees
            // (servo ÷ gear ratio). current_position holds RAW servo degrees and
            // would corrupt the bootstrap SVD fit — use telescope axes instead
            // (this mirrors the INDI driver's addSyncMeasurement).
            var mountPos = new MountPosition
            {
                Axis1 = state?.TelescopeAxis1 ?? 0,
                Axis2 = state?.TelescopeAxis2 ?? 0
            };

            // Expected catalog coordinates: ASCOM supplies J2000, the controller
            // works in JNow, so precess the catalog position to the apparent frame.
            var (raExpectedJNow, decExpectedJNow) = _conv.J2000ToJNow(raHours, decDegrees);
            var expected = new Coordinates
            {
                Ra = raExpectedJNow,
                Dec = decExpectedJNow,
                Epoch = 0.0
            };

            // Observed: the telescope's current on-sky pointing (JNow).
            var (raObserved, decObserved) = GetCurrentRaDec(state);
            var observed = new Coordinates
            {
                Ra = raObserved,
                Dec = decObserved,
                Epoch = 0.0
            };

            var measurement = new BootstrapMeasurement
            {
                Observed = observed,
                Expected = expected,
                MountPosition = mountPos,
                UseForInitialAlignment = true
            };

            _grpc.AddBootstrapMeasurement(measurement);
            _grpc.RunBootstrapCalibration();
        }

        // ============================================
        // Required ASCOM methods (minimal stubs)
        // ============================================

        /// <summary>
        /// Supported custom actions.  These mirror the management properties
        /// exposed by the INDI driver (configuration, calibration, homing,
        /// gamepad/LX200, encoder and controller-state control).
        /// </summary>
        public ArrayList SupportedActions => new ArrayList
        {
            "config_get",
            "config_set",
            "status_get",
            "axis_status",
            "hal_config_get",
            "bootstrap_status",
            "bootstrap_run",
            "bootstrap_clear",
            "bootstrap_mode",
            "tpoint_status",
            "tpoint_run",
            "tpoint_clear",
            "gamepad_start",
            "gamepad_stop",
            "lx200_start",
            "lx200_stop",
            "encoders_enable",
            "encoders_disable",
            "home",
            "emergency_stop",
            "clear_errors",
            "stop",
            "park",
            "unpark",
            "save_state",
            "load_state",
            "temperature",
            "pressure",
            "humidity",
            "tracking_rate_ra",
            "tracking_rate_dec",
            "guider_status",
            "derotator_status"
        };

        internal static Dictionary<string, string> ParseKeyValues(string text)
        {
            var result = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
            if (string.IsNullOrWhiteSpace(text))
                return result;

            foreach (var part in text.Split(new[] { '\n', '\r', ';' }, StringSplitOptions.RemoveEmptyEntries))
            {
                var line = part.Trim();
                if (line.Length == 0 || line.StartsWith("#"))
                    continue;

                int eq = line.IndexOf('=');
                if (eq <= 0)
                    continue;

                result[line.Substring(0, eq).Trim()] = line.Substring(eq + 1).Trim();
            }
            return result;
        }

        private static bool ParseBool(string value, bool fallback = false)
        {
            if (string.IsNullOrWhiteSpace(value))
                return fallback;

            switch (value.Trim().ToLowerInvariant())
            {
                case "1": case "true": case "yes": case "on": return true;
                case "0": case "false": case "no": case "off": return false;
                default: return fallback;
            }
        }

        private static double ParseDouble(string value, double fallback)
        {
            return double.TryParse(value, NumberStyles.Float, CultureInfo.InvariantCulture, out var parsed)
                ? parsed : fallback;
        }

        private string FormatConfig(Configuration config)
        {
            var sb = new StringBuilder(FormatControllerConfig(config));
            sb.AppendLine("driver_host=" + _host);
            sb.AppendLine("driver_port=" + _port);
            sb.AppendLine("driver_tls=" + _useSsl);
            return sb.ToString();
        }

        internal static string FormatControllerConfig(Configuration config)
        {
            var sb = new StringBuilder();
            sb.AppendLine("latitude=" + config.Latitude.ToString("R", CultureInfo.InvariantCulture));
            sb.AppendLine("longitude=" + config.Longitude.ToString("R", CultureInfo.InvariantCulture));
            sb.AppendLine("altitude=" + config.Altitude.ToString("R", CultureInfo.InvariantCulture));
            sb.AppendLine("mount_type=" + config.MountType);
            sb.AppendLine("tracking_mode=" + config.TrackingMode);
            sb.AppendLine("max_slew_rate=" + config.MaxSlewRate.ToString("R", CultureInfo.InvariantCulture));
            sb.AppendLine("max_tracking_rate=" + config.MaxTrackingRate.ToString("R", CultureInfo.InvariantCulture));
            sb.AppendLine("slew_acceleration=" + config.SlewAcceleration.ToString("R", CultureInfo.InvariantCulture));
            sb.AppendLine("tracking_acceleration=" + config.TrackingAcceleration.ToString("R", CultureInfo.InvariantCulture));
            sb.AppendLine("auto_track_after_slew=" + config.AutoTrackAfterSlew);
            sb.AppendLine("auto_track_after_calibration=" + config.AutoTrackAfterCalibration);
            sb.AppendLine("auto_track_after_goto=" + config.AutoTrackAfterGoto);
            sb.AppendLine("meridian_flip_enabled=" + config.MeridianFlipEnabled);
            sb.AppendLine("soft_limits_enabled=" + config.SoftLimitsEnabled);
            sb.AppendLine("enable_refraction_correction=" + config.EnableRefractionCorrection);
            sb.AppendLine("enable_guider=" + config.EnableGuider);
            sb.AppendLine("guider_max_correction=" + config.GuiderMaxCorrection.ToString("R", CultureInfo.InvariantCulture));
            sb.AppendLine("guider_aggression=" + config.GuiderAggression.ToString("R", CultureInfo.InvariantCulture));
            sb.AppendLine("use_encoders=" + config.UseEncoders);
            sb.AppendLine("encoders_absolute=" + config.EncodersAbsolute);
            sb.AppendLine("encoder_resolution=" + config.EncoderResolutionConfig.ToString("R", CultureInfo.InvariantCulture));
            sb.AppendLine("grpc_address=" + config.GrpcAddress);
            sb.AppendLine("grpc_port=" + config.GrpcPort);
            sb.AppendLine("network_max_connections=" + config.NetworkMaxConnections);
            sb.AppendLine("network_enable_ssl=" + config.NetworkEnableSsl);
            sb.AppendLine("log_level=" + config.LogLevel);
            sb.AppendLine("log_console_output=" + config.LogConsoleOutput);
            return sb.ToString();
        }

        internal static void ApplyConfig(Configuration config, Dictionary<string, string> values)
        {
            foreach (var pair in values)
            {
                switch (pair.Key.ToLowerInvariant())
                {
                    case "latitude": config.Latitude = ParseDouble(pair.Value, config.Latitude); break;
                    case "longitude": config.Longitude = ParseDouble(pair.Value, config.Longitude); break;
                    case "altitude": config.Altitude = ParseDouble(pair.Value, config.Altitude); break;
                    case "max_slew_rate": config.MaxSlewRate = ParseDouble(pair.Value, config.MaxSlewRate); break;
                    case "max_tracking_rate": config.MaxTrackingRate = ParseDouble(pair.Value, config.MaxTrackingRate); break;
                    case "slew_acceleration": config.SlewAcceleration = ParseDouble(pair.Value, config.SlewAcceleration); break;
                    case "tracking_acceleration": config.TrackingAcceleration = ParseDouble(pair.Value, config.TrackingAcceleration); break;
                    case "guider_max_correction": config.GuiderMaxCorrection = ParseDouble(pair.Value, config.GuiderMaxCorrection); break;
                    case "guider_aggression": config.GuiderAggression = ParseDouble(pair.Value, config.GuiderAggression); break;
                    case "encoder_resolution": config.EncoderResolutionConfig = ParseDouble(pair.Value, config.EncoderResolutionConfig); break;
                    case "auto_track_after_slew": config.AutoTrackAfterSlew = ParseBool(pair.Value, config.AutoTrackAfterSlew); break;
                    case "auto_track_after_calibration": config.AutoTrackAfterCalibration = ParseBool(pair.Value, config.AutoTrackAfterCalibration); break;
                    case "auto_track_after_goto": config.AutoTrackAfterGoto = ParseBool(pair.Value, config.AutoTrackAfterGoto); break;
                    case "meridian_flip_enabled": config.MeridianFlipEnabled = ParseBool(pair.Value, config.MeridianFlipEnabled); break;
                    case "soft_limits_enabled": config.SoftLimitsEnabled = ParseBool(pair.Value, config.SoftLimitsEnabled); break;
                    case "enable_refraction_correction": config.EnableRefractionCorrection = ParseBool(pair.Value, config.EnableRefractionCorrection); break;
                    case "enable_guider": config.EnableGuider = ParseBool(pair.Value, config.EnableGuider); break;
                    case "use_encoders": config.UseEncoders = ParseBool(pair.Value, config.UseEncoders); break;
                    case "encoders_absolute": config.EncodersAbsolute = ParseBool(pair.Value, config.EncodersAbsolute); break;
                    case "network_enable_ssl": config.NetworkEnableSsl = ParseBool(pair.Value, config.NetworkEnableSsl); break;
                    case "log_console_output": config.LogConsoleOutput = ParseBool(pair.Value, config.LogConsoleOutput); break;
                    case "grpc_address": config.GrpcAddress = pair.Value; break;
                    case "grpc_port": config.GrpcPort = (int)ParseDouble(pair.Value, config.GrpcPort); break;
                    case "network_max_connections": config.NetworkMaxConnections = (int)ParseDouble(pair.Value, config.NetworkMaxConnections); break;
                    case "log_level": config.LogLevel = pair.Value; break;
                    case "tracking_mode": config.TrackingMode = pair.Value; break;
                    case "mount_type":
                    {
                        var mt = pair.Value.Trim().ToLowerInvariant();
                        config.MountType = mt == "alt_az" || mt == "altaz" ? MountType.AltAz
                            : mt == "casual" ? MountType.Casual
                            : MountType.Equatorial;
                        break;
                    }
                }
            }
        }

        private static string FormatState(ControllerState state)
        {
            var sb = new StringBuilder();
            sb.AppendLine("status=" + state.Status);
            sb.AppendLine("ra=" + state.CurrentRa.ToString("R", CultureInfo.InvariantCulture));
            sb.AppendLine("dec=" + state.CurrentDec.ToString("R", CultureInfo.InvariantCulture));
            sb.AppendLine("telescope_axis1=" + state.TelescopeAxis1.ToString("R", CultureInfo.InvariantCulture));
            sb.AppendLine("telescope_axis2=" + state.TelescopeAxis2.ToString("R", CultureInfo.InvariantCulture));
            sb.AppendLine("pier_side=" + state.PierSide);
            sb.AppendLine("tracking_rate_ra=" + state.TrackingRateRa.ToString("R", CultureInfo.InvariantCulture));
            sb.AppendLine("tracking_rate_dec=" + state.TrackingRateDec.ToString("R", CultureInfo.InvariantCulture));
            sb.AppendLine("temperature=" + state.Temperature.ToString("R", CultureInfo.InvariantCulture));
            sb.AppendLine("pressure=" + state.Pressure.ToString("R", CultureInfo.InvariantCulture));
            sb.AppendLine("humidity=" + state.Humidity.ToString("R", CultureInfo.InvariantCulture));
            sb.AppendLine("guider_active=" + state.GuiderActive);
            sb.AppendLine("tpoint_calibrated=" + (state.TpointParams?.Calibrated ?? false));
            sb.AppendLine("bootstrap_calibrated=" + (state.BootstrapStatus?.Calibrated ?? false));
            return sb.ToString();
        }

        private BootstrapMode ParseBootstrapMode(string value)
        {
            switch ((value ?? string.Empty).Trim().ToLowerInvariant())
            {
                case "manual": return BootstrapMode.BootstrapManual;
                case "hybrid": return BootstrapMode.BootstrapHybrid;
                case "automatic": case "auto": return BootstrapMode.BootstrapAutomatic;
                default: throw new ArgumentException("bootstrap_mode must be manual, hybrid or automatic");
            }
        }

        /// <summary>
        /// Execute a custom action.  Parameters use the form key=value;key=value
        /// (newlines are also accepted).  Configuration keys match config_get.
        /// </summary>
        public string Action(string actionName, string actionParameters)
        {
            var name = (actionName ?? string.Empty).Trim().ToLowerInvariant();
            var args = ParseKeyValues(actionParameters);

            try
            {
                switch (name)
                {
                    case "config_get":
                        return FormatConfig(_grpc.GetConfiguration());

                    case "config_set":
                    {
                        var config = _grpc.GetConfiguration();
                        ApplyConfig(config, args);
                        _grpc.UpdateConfiguration(config);
                        return "OK";
                    }

                    case "status_get":
                        return FormatState(_grpc.GetState());

                    case "axis_status":
                    {
                        var axis = _grpc.GetAxisStatus();
                        return $"position={axis.CurrentPosition:R};velocity={axis.CurrentVelocity:R};" +
                               $"target_position={axis.TargetPosition:R};target_velocity={axis.TargetVelocity:R};" +
                               $"moving={axis.Moving};target_reached={axis.TargetReached}";
                    }

                    case "hal_config_get":
                        return _grpc.GetHALConfig().ToString();

                    case "bootstrap_status":
                    {
                        var bs = _grpc.GetBootstrapStatus();
                        return $"calibrated={bs.Calibrated};measurements={bs.MeasurementCount};" +
                               $"state={bs.State};message={bs.StateMessage};" +
                               $"alignment_error_arcsec={bs.CurrentAlignmentErrorArcsec:R}";
                    }

                    case "bootstrap_run":
                    {
                        var result = _grpc.RunBootstrapCalibration();
                        return $"success={result.Success};measurements={result.MeasurementCount};" +
                               $"alignment_error_arcsec={result.AlignmentErrorArcsec:R};" +
                               $"rms_arcsec={result.ResidualRmsArcsec:R};message={result.ErrorMessage}";
                    }

                    case "bootstrap_clear":
                        _grpc.ClearBootstrapMeasurements();
                        return "OK";

                    case "bootstrap_mode":
                    {
                        var modeValue = args.TryGetValue("mode", out var m) ? m :
                            (args.TryGetValue("bootstrap_mode", out var bm) ? bm : string.Empty);
                        var mode = ParseBootstrapMode(modeValue);
                        _grpc.SetBootstrapMode(new BootstrapModeRequest { Mode = mode });
                        return "OK";
                    }

                    case "tpoint_status":
                    {
                        var tp = _grpc.GetTPointParameters();
                        return $"calibrated={tp.Calibrated};chi_squared={tp.ChiSquared:R};" +
                               $"coefficients={string.Join(",", tp.Coefficients)}";
                    }

                    case "tpoint_run":
                        _grpc.RunTPointCalibration();
                        return "OK";

                    case "tpoint_clear":
                        _grpc.ClearTPointMeasurements();
                        return "OK";

                    // Auto-bootstrap (slew/measure orchestration) lives in the
                    // Web proxy; the C++ RPC only validates preconditions, so it
                    // is intentionally not exposed here.  Use the Web UI for
                    // automatic bootstrap.

                    case "gamepad_start":
                        _grpc.StartGamepad();
                        return "OK";

                    case "gamepad_stop":
                        _grpc.StopGamepad();
                        return "OK";

                    case "lx200_start":
                    {
                        var lx = _grpc.StartLx200();
                        return $"running={lx.Running};port={lx.Port};baud={lx.BaudRate}";
                    }

                    case "lx200_stop":
                    {
                        var lx = _grpc.StopLx200();
                        return $"running={lx.Running};port={lx.Port};baud={lx.BaudRate}";
                    }

                    case "encoders_enable":
                    {
                        var config = _grpc.GetConfiguration();
                        _grpc.EnableEncoders(new EncoderConfig
                        {
                            Type = config.EncodersAbsolute
                                ? EncoderConfig.Types.EncoderType.Absolute
                                : EncoderConfig.Types.EncoderType.Incremental,
                            Resolution = config.EncoderResolutionConfig,
                            UseFeedback = true
                        });
                        return "OK";
                    }

                    case "encoders_disable":
                        _grpc.DisableEncoders();
                        return "OK";

                    case "home":
                    {
                        var state = _grpc.GetState();
                        _grpc.Home(new MountHomingRequest
                        {
                            Axis1 = state.TelescopeAxis1,
                            Axis2 = state.TelescopeAxis2
                        });
                        return $"OK;axis1={state.TelescopeAxis1:R};axis2={state.TelescopeAxis2:R}";
                    }

                    case "emergency_stop":
                        _grpc.EmergencyStop(new EmergencyStopRequest { AxisId = -1, ResetAfter = false });
                        return "OK";

                    case "clear_errors":
                        _grpc.ClearErrors();
                        return "OK";

                    case "stop":
                        _grpc.Stop();
                        return "OK";

                    case "park":
                        _grpc.Park();
                        return "OK";

                    case "unpark":
                        _grpc.Unpark();
                        return "OK";

                    case "save_state":
                    {
                        var response = _grpc.SaveState(new StateSaveRequest { IncludeMeasurements = true });
                        return $"OK;file={response.FilePath};size={response.FileSize}";
                    }

                    case "load_state":
                        _grpc.LoadState(new StateLoadRequest());
                        return "OK";

                    case "temperature":
                        return (_grpc.GetState().Temperature).ToString("F2", CultureInfo.InvariantCulture);

                    case "pressure":
                        return (_grpc.GetState().Pressure).ToString("F2", CultureInfo.InvariantCulture);

                    case "humidity":
                        return (_grpc.GetState().Humidity).ToString("F2", CultureInfo.InvariantCulture);

                    case "tracking_rate_ra":
                        return (_grpc.GetState().TrackingRateRa).ToString("F6", CultureInfo.InvariantCulture);

                    case "tracking_rate_dec":
                        return (_grpc.GetState().TrackingRateDec).ToString("F6", CultureInfo.InvariantCulture);

                    case "guider_status":
                        return $"active={_grpc.GetState().GuiderActive}";

                    case "derotator_status":
                        // The derotator is a separate gRPC service; this driver
                        // does not create a derotator stub yet.
                        return "derotator: not available";

                    default:
                        throw new NotSupportedException($"Action '{actionName}' is not supported.");
                }
            }
            catch (Exception ex)
            {
                return "ERROR: " + ex.Message;
            }
        }

        /// <summary>
        /// Not implemented (always returns null).
        /// </summary>
        public ArrayList SupportedRates => null;

        /// <summary>
        /// Sidereal tracking rate (the controller tracks at sidereal rate).
        /// </summary>
        public DriveRates TrackingRate
        {
            get => DriveRates.driveSidereal;
            set
            {
                if (value != DriveRates.driveSidereal)
                    throw new NotSupportedException("Only sidereal tracking is supported");
            }
        }

        /// <summary>
        /// Not implemented (returns null).
        /// </summary>
        public ITrackingRates TrackingRates => null;

        /// <summary>
        /// Not implemented.
        /// </summary>
        public IAxisRates AxisRates(TelescopeAxes axis) => null;

        /// <summary>
        /// Not implemented (returns true if connected).
        /// </summary>
        public bool CanMoveAxis(TelescopeAxes axis) => Connected;

        /// <summary>
        /// Not implemented (returns false, setter ignored).
        /// </summary>
        public bool DoesRefraction
        {
            get => false;
            set { /* refraction correction is handled by the controller */ }
        }

        /// <summary>
        /// Not implemented (returns false).
        /// </summary>
        public bool CanFindHome => false;

        /// <summary>
        /// Not implemented.
        /// </summary>
        public bool CanPark => true;

        /// <summary>
        /// Not implemented.
        /// </summary>
        public bool CanPulseGuide => true;

        /// <summary>
        /// Not implemented.
        /// </summary>
        public bool CanSetDeclinationRate => false;

        /// <summary>
        /// Not implemented.
        /// </summary>
        public bool CanSetGuideRates => false;

        /// <summary>
        /// Not implemented.
        /// </summary>
        public bool CanSetPark => true;

        /// <summary>
        /// Not implemented.
        /// </summary>
        public bool CanSetPierSide => false;

        /// <summary>
        /// Not implemented.
        /// </summary>
        public bool CanSetRightAscensionRate => false;

        /// <summary>
        /// Not implemented.
        /// </summary>
        public bool CanSetTracking => true;

        /// <summary>
        /// Not implemented.
        /// </summary>
        public bool CanSlew => true;

        /// <summary>
        /// Not implemented.
        /// </summary>
        public bool CanSlewAsync => true;

        /// <summary>
        /// Not implemented.
        /// </summary>
        public bool CanSync => true;

        /// <summary>
        /// Not implemented.
        /// </summary>
        public bool CanUnpark => true;

        /// <summary>
        /// Not implemented.
        /// </summary>
        public double DeclinationRate { get => 0; set { } }

        /// <summary>
        /// Dec guide rate in degrees per second (ASCOM native units).
        /// 0.5× sidereal = 0.002089°/s = 7.52 arcsec/s (matching PulseGuide).
        /// </summary>
        public double GuideRateDeclination { get => GuideRateDegPerSec; set { } }

        /// <summary>
        /// RA guide rate in degrees per second (ASCOM native units).
        /// 0.5× sidereal = 0.002089°/s = 7.52 arcsec/s (matching PulseGuide).
        /// </summary>
        public double GuideRateRightAscension { get => GuideRateDegPerSec; set { } }

        /// <summary>
        /// Not implemented.
        /// </summary>
        public double RightAscensionRate { get => 0; set { } }

        /// <summary>
        /// Not implemented.
        /// </summary>
        public double Altitude
        {
            get
            {
                var state = _cache.GetState();
                if (state == null) return 0;

                var (raJNow, decJNow) = GetCurrentRaDec(state);
                var (alt, _) = _conv.RaDecToHorizontal(raJNow, decJNow, ApproximateLst());
                return alt;
            }
        }

        /// <summary>
        /// Not implemented.
        /// </summary>
        public double Azimuth
        {
            get
            {
                var state = _cache.GetState();
                if (state == null) return 0;

                var (raJNow, decJNow) = GetCurrentRaDec(state);
                var (_, az) = _conv.RaDecToHorizontal(raJNow, decJNow, ApproximateLst());
                return az;
            }
        }

        /// <summary>
        /// Not implemented (returns false).
        /// </summary>
        public bool AtHome => false;

        /// <summary>
        /// Not implemented (returns true if parked).
        /// </summary>
        public bool AtPark => _cache.GetMountStatus() == ControllerState.Types.MountStatus.Parked;

        /// <summary>
        /// Not implemented.
        /// </summary>
        public double ApertureDiameter => 0;

        /// <summary>
        /// Not implemented.
        /// </summary>
        public double ApertureArea => 0;

        /// <summary>
        /// Not implemented.
        /// </summary>
        public double FocalLength => 0;

        /// <summary>
        /// Not implemented.
        /// </summary>
        public EquatorialCoordinateType EquatorialSystem => EquatorialCoordinateType.equJ2000;

        /// <summary>
        /// Not implemented.
        /// </summary>
        public void FindHome() { throw new NotSupportedException(); }

        /// <summary>
        /// Move specified axis at the given rate.
        /// Rate > 0 moves positive direction, rate < 0 negative, rate = 0 stops.
        /// Uses VELOCITY_CONTROL mode via gRPC ControlAxis.
        /// </summary>
        public void MoveAxis(TelescopeAxes axis, double rate)
        {
            EnsureConnected();

            int axisId;
            switch (axis)
            {
                case TelescopeAxes.axisPrimary:   // RA / Az
                    axisId = 0;
                    break;
                case TelescopeAxes.axisSecondary: // Dec / Alt
                    axisId = 1;
                    break;
                case TelescopeAxes.axisTertiary:  // Rotator
                    axisId = 2;
                    break;
                default:
                    throw new ArgumentOutOfRangeException(nameof(axis), axis, "Unknown axis");
            }

            if (rate == 0.0)
            {
                // Stop the axis
                _grpc.StopAxis(new AxisStopRequest { AxisId = axisId });
            }
            else
            {
                // The controller's VELOCITY_CONTROL expects SERVO degrees/second,
                // while ASCOM MoveAxis supplies TELESCOPE degrees/second.  Scale
                // by the gear ratio (mirrors the INDI driver MoveWE/MoveNS);
                // without it the drive moves 1/gear too slowly and PHD2
                // calibration fails with "the star did not move enough".
                double gearRatio = GetAxisGearRatio(axisId);
                double servoRate = rate * gearRatio;

                _grpc.ControlAxis(new AxisControlRequest
                {
                    AxisId = axisId,
                    Mode = AxisControlMode.VelocityControl,
                    TargetVelocity = servoRate,
                    Relative = false
                });
            }
        }

        /// <summary>
        /// Return the gear ratio for an axis (0 = HA/RA, 1 = Dec), falling back
        /// to 360.0 when the controller configuration is unavailable or unset.
        /// </summary>
        private double GetAxisGearRatio(int axisId)
        {
            try
            {
                var config = _grpc.GetConfiguration();
                double gear = axisId == 0
                    ? (config.HaAxisParams != null ? config.HaAxisParams.GearRatio : 0.0)
                    : (config.DecAxisParams != null ? config.DecAxisParams.GearRatio : 0.0);
                return gear > 0.0 ? gear : 360.0;
            }
            catch
            {
                return 360.0;
            }
        }

        /// <summary>
        /// Set the current position as the park position.
        /// Reads current position via GetState and updates configuration.
        /// </summary>
        public void SetPark()
        {
            EnsureConnected();

            var state = _cache.GetState();
            if (state == null)
                throw new InvalidOperationException("Cannot set park: no controller state available.");

            var config = _grpc.GetConfiguration();
            // Set park position to current mount position (axis1, axis2)
            config.ParkPositionAxis1 = state.CurrentPosition?.Axis1 ?? 0;
            config.ParkPositionAxis2 = state.CurrentPosition?.Axis2 ?? 0;
            _grpc.UpdateConfiguration(config);
        }

        /// <summary>
        /// Not implemented.
        /// </summary>
        public void SlewToAltAzAsync(double altitude, double azimuth)
        {
            EnsureConnected();
            _grpc.SlewToHorizontal(new HorizontalCoordinates
            {
                Altitude = altitude,
                Azimuth = azimuth
            });
        }

        /// <summary>
        /// Not implemented.
        /// </summary>
        public void SlewToAltAz(double altitude, double azimuth)
        {
            SlewToAltAzAsync(altitude, azimuth);
        }

        /// <summary>
        /// Not implemented.
        /// </summary>
        public void SlewToCoordinates(double raHours, double decDegrees)
        {
            SlewToCoordinatesAsync(raHours, decDegrees);
        }

        /// <summary>
        /// Not implemented.
        /// </summary>
        public void SlewToTarget()
        {
            SlewToTargetAsync();
        }

        /// <summary>
        /// Not implemented.
        /// </summary>
        public void SyncToTarget()
        {
            SyncToCoordinates(_targetRa, _targetDec);
        }

        // ============================================
        // ITelescopeV3 members required for COM/ASCOM clients
        // ============================================

        /// <summary>Alignment mode reported to ASCOM.</summary>
        public AlignmentModes AlignmentMode =>
            _mountType == MountType.AltAz ? AlignmentModes.algAltAz : AlignmentModes.algGermanPolar;

        /// <summary>Alt/Az slewing is supported.</summary>
        public bool CanSlewAltAz => true;

        /// <summary>Asynchronous Alt/Az slewing is supported.</summary>
        public bool CanSlewAltAzAsync => true;

        /// <summary>Alt/Az Sync is not implemented.</summary>
        public bool CanSyncAltAz => false;

        /// <summary>Pulse guide state is not tracked; a guide pulse is fire-and-forget.</summary>
        public bool IsPulseGuiding => false;

        /// <summary>Approximate local sidereal time in hours.</summary>
        public double SiderealTime => ApproximateLst();

        /// <summary>Configurable settle time (not used by the controller).</summary>
        public short SlewSettleTime { get; set; }

        /// <summary>UTC date/time as reported by the driver.</summary>
        public DateTime UTCDate
        {
            get => DateTime.UtcNow;
            set { /* the controller uses the host system clock */ }
        }

        /// <summary>
        /// Destination pier side for a target. The controller decides the
        /// actual flip, so report the current side.
        /// </summary>
        public PierSide DestinationSideOfPier(double rightAscension, double declination) => SideOfPier;

        /// <summary>Alt/Az Sync is not implemented.</summary>
        public void SyncToAltAz(double altitude, double azimuth)
        {
            throw new NotSupportedException("SyncToAltAz is not supported");
        }

        /// <summary>Raw command passthrough is not supported.</summary>
        public void CommandBlind(string command, bool raw)
        {
            throw new NotSupportedException("CommandBlind is not supported");
        }

        /// <summary>Raw command passthrough is not supported.</summary>
        public bool CommandBool(string command, bool raw)
        {
            throw new NotSupportedException("CommandBool is not supported");
        }

        /// <summary>Raw command passthrough is not supported.</summary>
        public string CommandString(string command, bool raw)
        {
            throw new NotSupportedException("CommandString is not supported");
        }

        /// <summary>
        /// Not implemented (returns empty).
        /// </summary>
        public ArrayList Rates => null;

        // ============================================
        // Disposal
        // ============================================

        public void Dispose()
        {
            if (!_disposed)
            {
                _cache?.Dispose();
                _grpc?.Dispose();
                _disposed = true;
            }
        }

        // ============================================
        // Helpers
        // ============================================

        private void EnsureConnected()
        {
            if (!Connected)
                throw new InvalidOperationException(
                    "Mount is not connected. Set Connected = true first.");
        }

        /// <summary>
        /// Return the telescope's current on-sky position in the apparent (JNow)
        /// frame. Prefers the controller's corrected current_ra/current_dec, and
        /// falls back to telescope axes for older controllers.
        /// </summary>
        private (double RaHours, double DecDegrees) GetCurrentRaDec(ControllerState state)
        {
            if (state == null)
                return (0, 0);

            // current_ra/current_dec are the corrected on-sky position (JNow).
            if (state.CurrentRa != 0.0 || state.CurrentDec != 0.0)
            {
                double ra = state.CurrentRa % 24.0;
                if (ra < 0) ra += 24.0;
                return (ra, state.CurrentDec);
            }

            // Fallback: telescope axes are TELESCOPE degrees (servo ÷ gear ratio),
            // already normalized by the controller. current_position holds RAW
            // servo degrees and must NOT be used here.
            double haDeg = state.TelescopeAxis1;
            double decDeg = state.TelescopeAxis2;
            if (decDeg > 180.0) decDeg -= 360.0;

            double haHours = haDeg / 15.0;
            if (haHours > 12.0) haHours -= 24.0;
            else if (haHours < -12.0) haHours += 24.0;

            double raHours = ApproximateLst() - haHours;
            raHours = ((raHours % 24.0) + 24.0) % 24.0;
            return (raHours, decDeg);
        }

        /// <summary>
        /// Approximate Local Sidereal Time from system time and longitude.
        /// This is a simplified calculation. The controller performs precise LST internally.
        /// </summary>
        private double ApproximateLst()
        {
            // Julian Date approximation since J2000.0
            DateTime utcNow = DateTime.UtcNow;
            double jd = utcNow.ToOADate() + 2415018.5;
            double jd2000 = jd - 2451545.0;

            // Greenwich Mean Sidereal Time in hours
            double gmst = 18.697374558 + 24.06570982441908 * jd2000;
            gmst = gmst % 24.0;
            if (gmst < 0) gmst += 24.0;

            // Convert to Local Sidereal Time
            double lst = gmst + _siteLongitude / 15.0;
            lst = lst % 24.0;
            if (lst < 0) lst += 24.0;

            return lst;
        }
    }
}
