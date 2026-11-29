using System;
using System.Collections.Generic;
using System.Drawing;
using System.Windows.Forms;

namespace AstroMount
{
    /// <summary>
    /// ASCOM setup dialog for the AstroMount Telescope driver.
    ///
    /// Three tabs:
    ///   Connection       — gRPC host / port / TLS and a health-check button.
    ///   Controller       — key=value controller configuration (get/apply),
    ///                      mirroring the INDI driver's management properties.
    ///   Maintenance      — bootstrap, TPOINT, homing, gamepad, LX200 and
    ///                      encoder/controller-state management actions.
    /// </summary>
    public class SetupDialog : Form
    {
        private TextBox _txtHost;
        private NumericUpDown _numPort;
        private CheckBox _chkSsl;
        private Label _lblStatus;

        private TextBox _txtConfig;
        private Label _lblConfigStatus;
        private TextBox _txtOutput;

        /// <summary>Configured gRPC host.</summary>
        public string Host => _txtHost.Text.Trim();

        /// <summary>Configured gRPC port.</summary>
        public int Port => (int)_numPort.Value;

        /// <summary>Whether TLS should be used.</summary>
        public bool UseSsl => _chkSsl.Checked;

        public SetupDialog(string host, int port, bool useSsl = false)
        {
            Text = "AstroMount Telescope — Setup";
            FormBorderStyle = FormBorderStyle.FixedDialog;
            MaximizeBox = false;
            MinimizeBox = false;
            StartPosition = FormStartPosition.CenterScreen;
            ClientSize = new Size(640, 610);

            var tabs = new TabControl
            {
                Location = new Point(8, 8),
                Size = new Size(624, 560),
            };

            tabs.TabPages.Add(BuildConnectionTab(host, port, useSsl));
            tabs.TabPages.Add(BuildControllerTab());
            tabs.TabPages.Add(BuildMaintenanceTab());

            var btnOk = new Button
            {
                Text = "OK",
                Location = new Point(470, 574),
                Width = 75,
                DialogResult = DialogResult.OK,
            };
            var btnCancel = new Button
            {
                Text = "Cancel",
                Location = new Point(551, 574),
                Width = 75,
                DialogResult = DialogResult.Cancel,
            };

            Controls.AddRange(new Control[] { tabs, btnOk, btnCancel });
            AcceptButton = btnOk;
            CancelButton = btnCancel;
        }

        private TabPage BuildConnectionTab(string host, int port, bool useSsl)
        {
            var page = new TabPage("Connection");

            var lblHost = new Label { Text = "gRPC Host:", Location = new Point(16, 26), AutoSize = true };
            _txtHost = new TextBox { Text = host, Location = new Point(130, 23), Width = 260 };

            var lblPort = new Label { Text = "Port:", Location = new Point(16, 62), AutoSize = true };
            _numPort = new NumericUpDown
            {
                Location = new Point(130, 59),
                Width = 100,
                Minimum = 1,
                Maximum = 65535,
                Value = port,
            };

            _chkSsl = new CheckBox
            {
                Text = "Use TLS (SSL)",
                Location = new Point(130, 94),
                AutoSize = true,
                Checked = useSsl,
            };

            var btnTest = new Button
            {
                Text = "Test Connection",
                Location = new Point(16, 130),
                Width = 130,
            };
            btnTest.Click += (s, e) => TestConnection();

            _lblStatus = new Label
            {
                Text = "",
                Location = new Point(16, 170),
                Size = new Size(580, 60),
                ForeColor = Color.DimGray,
            };

            var hint = new Label
            {
                Text = "Ustaw adres IP kontrolera (nie localhost, jeśli kontroler działa na innym komputerze).\r\n" +
                       "Port domyślny: 50051. TLS tylko gdy kontroler ma włączone SSL.",
                Location = new Point(16, 245),
                Size = new Size(580, 60),
                ForeColor = Color.DimGray,
            };

            page.Controls.AddRange(new Control[] { lblHost, _txtHost, lblPort, _numPort, _chkSsl, btnTest, _lblStatus, hint });
            return page;
        }

        private TabPage BuildControllerTab()
        {
            var page = new TabPage("Controller");

            var lblHint = new Label
            {
                Text = "Konfiguracja kontrolera w formacie key=value (jedna para na linię).\r\n" +
                       "Edytuj wartości i kliknij Apply. Refresh odczytuje aktualną konfigurację.",
                Location = new Point(12, 10),
                Size = new Size(590, 40),
                ForeColor = Color.DimGray,
            };

            _txtConfig = new TextBox
            {
                Location = new Point(12, 55),
                Size = new Size(590, 390),
                Multiline = true,
                ScrollBars = ScrollBars.Both,
                WordWrap = false,
                Font = new Font("Consolas", 9F),
                AcceptsReturn = true,
            };

            var btnRefresh = new Button { Text = "Refresh", Location = new Point(12, 455), Width = 100 };
            btnRefresh.Click += (s, e) => RefreshConfig();

            var btnApply = new Button { Text = "Apply", Location = new Point(120, 455), Width = 100 };
            btnApply.Click += (s, e) => ApplyConfig();

            _lblConfigStatus = new Label
            {
                Text = "",
                Location = new Point(230, 460),
                Size = new Size(370, 25),
                ForeColor = Color.DimGray,
            };

            page.Controls.AddRange(new Control[] { lblHint, _txtConfig, btnRefresh, btnApply, _lblConfigStatus });
            return page;
        }

        private TabPage BuildMaintenanceTab()
        {
            var page = new TabPage("Maintenance");

            var panel = new FlowLayoutPanel
            {
                Location = new Point(12, 10),
                Size = new Size(590, 220),
                FlowDirection = FlowDirection.LeftToRight,
                WrapContents = true,
                AutoScroll = true,
            };

            AddMaintenanceButton(panel, "Bootstrap status", "bootstrap_status");
            AddMaintenanceButton(panel, "Bootstrap run", "bootstrap_run");
            AddMaintenanceButton(panel, "Bootstrap clear", "bootstrap_clear");
            AddMaintenanceButton(panel, "TPOINT status", "tpoint_status");
            AddMaintenanceButton(panel, "TPOINT run", "tpoint_run");
            AddMaintenanceButton(panel, "TPOINT clear", "tpoint_clear");
            AddMaintenanceButton(panel, "Home", "home");
            AddMaintenanceButton(panel, "Clear errors", "clear_errors");
            AddMaintenanceButton(panel, "Emergency stop", "emergency_stop");
            AddMaintenanceButton(panel, "Gamepad start", "gamepad_start");
            AddMaintenanceButton(panel, "Gamepad stop", "gamepad_stop");
            AddMaintenanceButton(panel, "LX200 start", "lx200_start");
            AddMaintenanceButton(panel, "LX200 stop", "lx200_stop");
            AddMaintenanceButton(panel, "Encoders enable", "encoders_enable");
            AddMaintenanceButton(panel, "Encoders disable", "encoders_disable");

            var btnClearOutput = new Button
            {
                Text = "Clear output",
                Location = new Point(12, 238),
                Width = 110,
            };
            btnClearOutput.Click += (s, e) => _txtOutput.Clear();

            _txtOutput = new TextBox
            {
                Location = new Point(12, 270),
                Size = new Size(590, 250),
                Multiline = true,
                ReadOnly = true,
                ScrollBars = ScrollBars.Both,
                WordWrap = false,
                Font = new Font("Consolas", 9F),
            };

            page.Controls.AddRange(new Control[] { panel, btnClearOutput, _txtOutput });
            return page;
        }

        private void AddMaintenanceButton(Control parent, string text, string action)
        {
            var button = new Button
            {
                Text = text,
                Width = 140,
                Height = 30,
                Margin = new Padding(3),
            };
            button.Click += (s, e) => RunMaintenance(action);
            parent.Controls.Add(button);
        }

        private void AppendOutput(string text)
        {
            _txtOutput.AppendText(
                DateTime.Now.ToString("HH:mm:ss") + "  " + text + Environment.NewLine);
        }

        private void RunWithClient(string label, Func<GrpcClient, string> action)
        {
            try
            {
                using (var client = new GrpcClient(Host, Port, UseSsl))
                {
                    client.Connect();
                    var result = action(client);
                    AppendOutput(label + ": " + result);
                }
            }
            catch (Exception ex)
            {
                AppendOutput(label + " ERROR: " + ex.Message);
            }
        }

        private void TestConnection()
        {
            _lblStatus.Text = "Testing…";
            _lblStatus.ForeColor = Color.DimGray;
            Cursor = Cursors.WaitCursor;
            try
            {
                using (var client = new GrpcClient(Host, Port, UseSsl))
                {
                    client.Connect();
                    var health = client.CheckHealth();
                    _lblStatus.Text = "OK — controller is SERVING (" + health.Status + ").";
                    _lblStatus.ForeColor = Color.Green;
                }
            }
            catch (Exception ex)
            {
                _lblStatus.Text = "FAILED: " + ex.Message;
                _lblStatus.ForeColor = Color.Red;
            }
            finally
            {
                Cursor = Cursors.Default;
            }
        }

        private void RefreshConfig()
        {
            _lblConfigStatus.Text = "Refreshing…";
            _lblConfigStatus.ForeColor = Color.DimGray;
            try
            {
                using (var client = new GrpcClient(Host, Port, UseSsl))
                {
                    client.Connect();
                    var config = client.GetConfiguration();
                    _txtConfig.Text = AstroMountTelescope.FormatControllerConfig(config);
                    _lblConfigStatus.Text = "Configuration loaded.";
                    _lblConfigStatus.ForeColor = Color.Green;
                }
            }
            catch (Exception ex)
            {
                _lblConfigStatus.Text = "FAILED: " + ex.Message;
                _lblConfigStatus.ForeColor = Color.Red;
            }
        }

        private void ApplyConfig()
        {
            _lblConfigStatus.Text = "Applying…";
            _lblConfigStatus.ForeColor = Color.DimGray;
            try
            {
                var values = AstroMountTelescope.ParseKeyValues(_txtConfig.Text);
                using (var client = new GrpcClient(Host, Port, UseSsl))
                {
                    client.Connect();
                    var config = client.GetConfiguration();
                    AstroMountTelescope.ApplyConfig(config, values);
                    client.UpdateConfiguration(config);
                    _lblConfigStatus.Text = "Configuration applied and saved in controller.";
                    _lblConfigStatus.ForeColor = Color.Green;
                }
            }
            catch (Exception ex)
            {
                _lblConfigStatus.Text = "FAILED: " + ex.Message;
                _lblConfigStatus.ForeColor = Color.Red;
            }
        }

        private void RunMaintenance(string action)
        {
            switch (action)
            {
                case "bootstrap_status":
                    RunWithClient("Bootstrap status", c => c.GetBootstrapStatus().ToString());
                    break;
                case "bootstrap_run":
                    RunWithClient("Bootstrap run", c => c.RunBootstrapCalibration().ToString());
                    break;
                case "bootstrap_clear":
                    RunWithClient("Bootstrap clear", c => { c.ClearBootstrapMeasurements(); return "OK"; });
                    break;
                case "tpoint_status":
                    RunWithClient("TPOINT status", c => c.GetTPointParameters().ToString());
                    break;
                case "tpoint_run":
                    RunWithClient("TPOINT run", c => { c.RunTPointCalibration(); return "OK"; });
                    break;
                case "tpoint_clear":
                    RunWithClient("TPOINT clear", c => { c.ClearTPointMeasurements(); return "OK"; });
                    break;
                case "home":
                    RunWithClient("Home", c =>
                    {
                        var state = c.GetState();
                        c.Home(new MountHomingRequest
                        {
                            Axis1 = state.TelescopeAxis1,
                            Axis2 = state.TelescopeAxis2,
                        });
                        return "OK, axis1=" + state.TelescopeAxis1.ToString("F4") +
                               ", axis2=" + state.TelescopeAxis2.ToString("F4");
                    });
                    break;
                case "clear_errors":
                    RunWithClient("Clear errors", c => { c.ClearErrors(); return "OK"; });
                    break;
                case "emergency_stop":
                    RunWithClient("Emergency stop", c =>
                    {
                        c.EmergencyStop(new EmergencyStopRequest { AxisId = -1, ResetAfter = false });
                        return "OK";
                    });
                    break;
                case "gamepad_start":
                    RunWithClient("Gamepad start", c => { c.StartGamepad(); return "OK"; });
                    break;
                case "gamepad_stop":
                    RunWithClient("Gamepad stop", c => { c.StopGamepad(); return "OK"; });
                    break;
                case "lx200_start":
                    RunWithClient("LX200 start", c => c.StartLx200().ToString());
                    break;
                case "lx200_stop":
                    RunWithClient("LX200 stop", c => c.StopLx200().ToString());
                    break;
                case "encoders_enable":
                    RunWithClient("Encoders enable", c =>
                    {
                        var config = c.GetConfiguration();
                        c.EnableEncoders(new EncoderConfig
                        {
                            Type = config.EncodersAbsolute
                                ? EncoderConfig.Types.EncoderType.Absolute
                                : EncoderConfig.Types.EncoderType.Incremental,
                            Resolution = config.EncoderResolutionConfig,
                            UseFeedback = true,
                        });
                        return "OK";
                    });
                    break;
                case "encoders_disable":
                    RunWithClient("Encoders disable", c => { c.DisableEncoders(); return "OK"; });
                    break;
                default:
                    AppendOutput("Unknown maintenance action: " + action);
                    break;
            }
        }
    }
}
