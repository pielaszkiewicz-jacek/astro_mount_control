using System;
using System.Diagnostics;
using System.Drawing;
using System.IO;
using System.IO.Compression;
using System.Linq;
using System.Reflection;
using System.Runtime.InteropServices;
using System.Security.Principal;
using System.Threading.Tasks;
using System.Windows.Forms;
using Microsoft.Win32;

namespace AstroMount.Installer
{
    /// <summary>
    /// Graphical installer for the AstroMount ASCOM telescope driver.
    ///
    /// The driver files are embedded in this executable as driver_payload.zip.
    /// The installer:
    ///   * stops known ASCOM clients,
    ///   * copies the driver and all dependencies,
    ///   * unblocks the files,
    ///   * verifies SetupDialog()/ITelescopeV3,
    ///   * registers the COM DLL in 32- and 64-bit views,
    ///   * writes the ASCOM profile entry.
    /// </summary>
    public class InstallerForm : Form
    {
        private const string DriverProgId = "AstroMount.Telescope";
        private const string DriverDisplayName = "AstroMount Telescope Controller";
        private const string PayloadResource = "AstroMountAscomSetup.driver_payload.zip";

        private readonly TextBox _txtInstallDir;
        private readonly CheckBox _chkAutoNewDir;
        private readonly Button _btnInstall;
        private readonly Button _btnUninstall;
        private readonly Button _btnClose;
        private readonly TextBox _txtLog;
        private readonly Label _lblStatus;

        private static readonly string[] KnownAscomProcesses =
        {
            "ASCOM.DeviceHub",
            "ASCOM.Remote",
            "ASCOM.Chooser",
            "ASCOM.Alpaca",
            "NINA",
            "PHD2",
            "SGP",
            "SequenceGenerator",
            "MaxIm_DL",
            "TheSkyX",
        };

        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern bool DeleteFile(string name);

        public InstallerForm()
        {
            Text = "AstroMount ASCOM Driver Setup";
            FormBorderStyle = FormBorderStyle.FixedDialog;
            MaximizeBox = false;
            MinimizeBox = false;
            StartPosition = FormStartPosition.CenterScreen;
            ClientSize = new Size(760, 620);

            var title = new Label
            {
                Text = "AstroMount ASCOM Telescope Driver",
                Location = new Point(16, 12),
                AutoSize = true,
                Font = new Font("Segoe UI", 14F, FontStyle.Bold),
            };

            var subtitle = new Label
            {
                Text = "Instaluje sterownik ASCOM, rejestruje COM (32/64-bit) i dodaje wpis w profilu ASCOM.",
                Location = new Point(18, 45),
                Size = new Size(720, 22),
                ForeColor = Color.DimGray,
            };

            var lblDir = new Label
            {
                Text = "Katalog instalacji:",
                Location = new Point(16, 82),
                AutoSize = true,
            };

            _txtInstallDir = new TextBox
            {
                Location = new Point(140, 79),
                Width = 500,
                Text = @"C:\Program Files\AstroMount",
            };

            var btnBrowse = new Button
            {
                Text = "...",
                Location = new Point(648, 77),
                Width = 90,
            };
            btnBrowse.Click += (s, e) => BrowseInstallDir();

            _chkAutoNewDir = new CheckBox
            {
                Text = "Jeśli katalog jest zablokowany, zainstaluj do nowego katalogu (AstroMount-<data>)",
                Location = new Point(140, 110),
                Width = 500,
                Checked = true,
            };

            _btnInstall = new Button
            {
                Text = "Zainstaluj",
                Location = new Point(16, 145),
                Width = 130,
                Height = 34,
            };
            _btnInstall.Click += async (s, e) => await RunInstallAsync();

            _btnUninstall = new Button
            {
                Text = "Odinstaluj",
                Location = new Point(154, 145),
                Width = 130,
                Height = 34,
            };
            _btnUninstall.Click += async (s, e) => await RunUninstallAsync();

            _btnClose = new Button
            {
                Text = "Zamknij",
                Location = new Point(648, 145),
                Width = 90,
                Height = 34,
            };
            _btnClose.Click += (s, e) => Close();

            _lblStatus = new Label
            {
                Text = "Gotowy.",
                Location = new Point(16, 190),
                Size = new Size(720, 24),
                ForeColor = Color.DimGray,
            };

            _txtLog = new TextBox
            {
                Location = new Point(16, 220),
                Size = new Size(720, 380),
                Multiline = true,
                ReadOnly = true,
                ScrollBars = ScrollBars.Both,
                WordWrap = false,
                Font = new Font("Consolas", 9F),
                BackColor = Color.White,
            };

            Controls.AddRange(new Control[]
            {
                title, subtitle, lblDir, _txtInstallDir, btnBrowse, _chkAutoNewDir,
                _btnInstall, _btnUninstall, _btnClose, _lblStatus, _txtLog
            });

            if (!IsAdministrator())
            {
                SetStatus("Brak uprawnień administratora — uruchom instalator jako administrator.", Color.Red);
            }
        }

        private static bool IsAdministrator()
        {
            try
            {
                var identity = WindowsIdentity.GetCurrent();
                var principal = new WindowsPrincipal(identity);
                return principal.IsInRole(WindowsBuiltInRole.Administrator);
            }
            catch
            {
                return false;
            }
        }

        private void BrowseInstallDir()
        {
            using (var dialog = new FolderBrowserDialog())
            {
                dialog.Description = "Wybierz katalog instalacji sterownika ASCOM";
                dialog.SelectedPath = _txtInstallDir.Text;
                if (dialog.ShowDialog(this) == DialogResult.OK)
                {
                    _txtInstallDir.Text = dialog.SelectedPath;
                }
            }
        }

        private void Log(string message)
        {
            if (InvokeRequired)
            {
                BeginInvoke(new Action<string>(Log), message);
                return;
            }
            _txtLog.AppendText(DateTime.Now.ToString("HH:mm:ss") + "  " + message + Environment.NewLine);
            _txtLog.SelectionStart = _txtLog.TextLength;
            _txtLog.ScrollToCaret();
        }

        private void SetStatus(string message, Color color)
        {
            if (InvokeRequired)
            {
                BeginInvoke(new Action<string, Color>(SetStatus), message, color);
                return;
            }
            _lblStatus.Text = message;
            _lblStatus.ForeColor = color;
        }

        private void SetBusy(bool busy)
        {
            if (InvokeRequired)
            {
                BeginInvoke(new Action<bool>(SetBusy), busy);
                return;
            }
            _btnInstall.Enabled = !busy;
            _btnUninstall.Enabled = !busy;
            _btnClose.Enabled = !busy;
            Cursor = busy ? Cursors.WaitCursor : Cursors.Default;
        }

        private async Task RunInstallAsync()
        {
            if (!IsAdministrator())
            {
                MessageBox.Show(this,
                    "Uruchom instalator jako administrator (prawy klik -> Uruchom jako administrator).",
                    "Brak uprawnień", MessageBoxButtons.OK, MessageBoxIcon.Error);
                return;
            }

            string installDir = _txtInstallDir.Text.Trim();
            if (string.IsNullOrWhiteSpace(installDir))
            {
                MessageBox.Show(this, "Podaj katalog instalacji.", "Błąd",
                    MessageBoxButtons.OK, MessageBoxIcon.Warning);
                return;
            }

            SetBusy(true);
            SetStatus("Instalacja w toku...", Color.DimGray);
            try
            {
                string effective = await Task.Run(() => InstallCore(installDir, _chkAutoNewDir.Checked));
                SetStatus("Instalacja zakończona: " + effective, Color.Green);
                Log("Gotowe. Uruchom klienta ASCOM i wybierz '" + DriverDisplayName + "'.");
            }
            catch (Exception ex)
            {
                Log("ERROR: " + ex);
                SetStatus("Instalacja nie powiodła się.", Color.Red);
                MessageBox.Show(this, ex.Message, "Błąd instalacji",
                    MessageBoxButtons.OK, MessageBoxIcon.Error);
            }
            finally
            {
                SetBusy(false);
            }
        }

        private async Task RunUninstallAsync()
        {
            if (!IsAdministrator())
            {
                MessageBox.Show(this,
                    "Uruchom instalator jako administrator (prawy klik -> Uruchom jako administrator).",
                    "Brak uprawnień", MessageBoxButtons.OK, MessageBoxIcon.Error);
                return;
            }

            string installDir = _txtInstallDir.Text.Trim();
            if (MessageBox.Show(this,
                    "Usunąć sterownik ASCOM z rejestru i katalogu:\r\n" + installDir + "?",
                    "Potwierdzenie", MessageBoxButtons.YesNo, MessageBoxIcon.Question)
                != DialogResult.Yes)
            {
                return;
            }

            SetBusy(true);
            SetStatus("Deinstalacja w toku...", Color.DimGray);
            try
            {
                await Task.Run(() => UninstallCore(installDir));
                SetStatus("Deinstalacja zakończona.", Color.Green);
            }
            catch (Exception ex)
            {
                Log("ERROR: " + ex);
                SetStatus("Deinstalacja nie powiodła się.", Color.Red);
                MessageBox.Show(this, ex.Message, "Błąd deinstalacji",
                    MessageBoxButtons.OK, MessageBoxIcon.Error);
            }
            finally
            {
                SetBusy(false);
            }
        }

        private string InstallCore(string installDir, bool autoNewDir)
        {
            string payloadDir = ExtractPayload();
            try
            {
                Log("Payload: " + payloadDir);
                StopAscomProcesses();

                string effective = CopyPayload(payloadDir, installDir, autoNewDir);
                UnblockFiles(effective);
                VerifyDriver(effective);
                RegisterDriver(effective);
                RegisterAscomProfile();
                Log("CLSID / CodeBase:");
                Log(ReadRegistrationInfo());
                return effective;
            }
            finally
            {
                TryDeleteDirectory(payloadDir);
            }
        }

        private void UninstallCore(string installDir)
        {
            StopAscomProcesses();

            string dll = Path.Combine(installDir, "AstroMountTelescope.dll");
            if (File.Exists(dll))
            {
                UnregisterDriver(dll);
            }

            DeleteAscomProfile();

            try
            {
                if (Directory.Exists(installDir))
                {
                    Directory.Delete(installDir, true);
                    Log("Usunięto katalog: " + installDir);
                }
            }
            catch (Exception ex)
            {
                Log("Nie można usunąć katalogu (może być zablokowany): " + ex.Message);
            }

            Log("Deinstalacja zakończona.");
        }

        private static string ExtractPayload()
        {
            Assembly asm = Assembly.GetExecutingAssembly();
            using (Stream stream = asm.GetManifestResourceStream(PayloadResource))
            {
                if (stream == null)
                {
                    throw new InvalidOperationException(
                        "Brak zasobu " + PayloadResource +
                        ". Zbuduj instalator przez scripts/build_ascom_installer.sh.");
                }

                string work = Path.Combine(Path.GetTempPath(),
                    "AstroMountAscomSetup-" + Guid.NewGuid().ToString("N"));
                string zip = work + ".zip";
                Directory.CreateDirectory(work);
                using (var file = File.Create(zip))
                {
                    stream.CopyTo(file);
                }
                ZipFile.ExtractToDirectory(zip, work);
                File.Delete(zip);
                return work;
            }
        }

        private string CopyPayload(string sourceDir, string targetDir, bool autoNewDir)
        {
            try
            {
                CopyDirectory(sourceDir, targetDir);
                Log("Skopiowano pliki do: " + targetDir);
                return targetDir;
            }
            catch (Exception ex)
            {
                if (!autoNewDir)
                {
                    throw new IOException(
                        "Nie można zapisać w '" + targetDir + "'. " +
                        "Zamknij aplikacje ASCOM lub włącz opcję nowego katalogu.\r\n" +
                        ex.Message, ex);
                }

                string newDir = targetDir.TrimEnd('\\') + "-" + DateTime.Now.ToString("yyyyMMdd-HHmmss");
                Log("Katalog docelowy zablokowany. Instaluję do: " + newDir);
                CopyDirectory(sourceDir, newDir);
                return newDir;
            }
        }

        private static void CopyDirectory(string sourceDir, string targetDir)
        {
            Directory.CreateDirectory(targetDir);
            foreach (string dir in Directory.GetDirectories(sourceDir, "*", SearchOption.AllDirectories))
            {
                Directory.CreateDirectory(dir.Replace(sourceDir, targetDir));
            }
            foreach (string file in Directory.GetFiles(sourceDir, "*", SearchOption.AllDirectories))
            {
                string destination = file.Replace(sourceDir, targetDir);
                File.Copy(file, destination, true);
            }
        }

        private static void UnblockFiles(string directory)
        {
            foreach (string file in Directory.GetFiles(directory, "*", SearchOption.AllDirectories))
            {
                // Usuwa strumień Zone.Identifier (MOTW). Brak strumienia jest OK.
                DeleteFile(file + ":Zone.Identifier");
            }
        }

        private void VerifyDriver(string directory)
        {
            string dll = Path.Combine(directory, "AstroMountTelescope.dll");
            if (!File.Exists(dll))
            {
                throw new FileNotFoundException("Brak pliku sterownika: " + dll);
            }

            try
            {
                Assembly asm = Assembly.ReflectionOnlyLoadFrom(dll);
                Type type = asm.GetType("AstroMount.AstroMountTelescope");
                if (type == null)
                {
                    throw new InvalidOperationException(
                        "DLL nie zawiera typu AstroMount.AstroMountTelescope.");
                }
                if (type.GetMethod("SetupDialog") == null)
                {
                    throw new InvalidOperationException(
                        "DLL nie zawiera metody SetupDialog() — to stara wersja.");
                }
                if (!type.GetInterfaces().Any(i => i.Name == "ITelescopeV3"))
                {
                    throw new InvalidOperationException(
                        "DLL nie implementuje ITelescopeV3 — to stara wersja.");
                }
                Log("Weryfikacja DLL: SetupDialog() + ITelescopeV3 OK.");
            }
            catch (InvalidOperationException)
            {
                throw;
            }
            catch (Exception ex)
            {
                Log("WARN: nie można zweryfikować DLL przez ReflectionOnlyLoad: " + ex.Message);
            }
        }

        private static void StopAscomProcesses()
        {
            foreach (string name in KnownAscomProcesses)
            {
                foreach (Process process in Process.GetProcessesByName(name))
                {
                    try
                    {
                        process.Kill();
                        process.WaitForExit(3000);
                    }
                    catch
                    {
                        // ignore protected processes
                    }
                }
            }

            foreach (Process process in Process.GetProcesses())
            {
                try
                {
                    if (process.Id == Process.GetCurrentProcess().Id)
                    {
                        continue;
                    }
                    if (process.Modules.Cast<ProcessModule>()
                        .Any(m => string.Equals(m.ModuleName, "AstroMountTelescope.dll",
                            StringComparison.OrdinalIgnoreCase)))
                    {
                        try
                        {
                            process.Kill();
                            process.WaitForExit(3000);
                        }
                        catch
                        {
                            // ignore
                        }
                    }
                }
                catch
                {
                    // access denied / protected process
                }
            }
        }

        private void RegisterDriver(string directory)
        {
            string dll = Path.Combine(directory, "AstroMountTelescope.dll");
            string[] regasms =
            {
                Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.Windows),
                    @"Microsoft.NET\Framework64\v4.0.30319\RegAsm.exe"),
                Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.Windows),
                    @"Microsoft.NET\Framework\v4.0.30319\RegAsm.exe"),
            };

            foreach (string regasm in regasms)
            {
                if (!File.Exists(regasm))
                {
                    Log("Pominięto brakujący RegAsm: " + regasm);
                    continue;
                }

                Log("Rejestracja: " + regasm);
                RunProcess(regasm, "/unregister \"" + dll + "\"");

                ProcessResult result = RunProcess(regasm, "/codebase \"" + dll + "\"");
                if (result.ExitCode != 0)
                {
                    throw new InvalidOperationException(
                        "RegAsm nie powiódł się (" + regasm + "), kod " + result.ExitCode +
                        ":\r\n" + result.Output);
                }
                if (!string.IsNullOrWhiteSpace(result.Output))
                {
                    Log(result.Output.Trim());
                }
            }
        }

        private static void UnregisterDriver(string dll)
        {
            string[] regasms =
            {
                Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.Windows),
                    @"Microsoft.NET\Framework64\v4.0.30319\RegAsm.exe"),
                Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.Windows),
                    @"Microsoft.NET\Framework\v4.0.30319\RegAsm.exe"),
            };

            foreach (string regasm in regasms)
            {
                if (File.Exists(regasm))
                {
                    RunProcess(regasm, "/unregister \"" + dll + "\"");
                }
            }
        }

        private static void RegisterAscomProfile()
        {
            using (RegistryKey baseKey = RegistryKey.OpenBaseKey(
                RegistryHive.LocalMachine, RegistryView.Registry32))
            using (RegistryKey key = baseKey.CreateSubKey(
                @"SOFTWARE\ASCOM\Telescope Drivers\" + DriverProgId))
            {
                if (key != null)
                {
                    key.SetValue("", DriverDisplayName);
                }
            }
        }

        private static void DeleteAscomProfile()
        {
            using (RegistryKey baseKey = RegistryKey.OpenBaseKey(
                RegistryHive.LocalMachine, RegistryView.Registry32))
            {
                baseKey.DeleteSubKeyTree(
                    @"SOFTWARE\ASCOM\Telescope Drivers\" + DriverProgId, false);
            }
        }

        private static string ReadRegistrationInfo()
        {
            try
            {
                using (RegistryKey prog = Registry.ClassesRoot.OpenSubKey(DriverProgId + @"\CLSID"))
                {
                    object clsidValue = prog?.GetValue("");
                    string clsid = clsidValue?.ToString();
                    if (string.IsNullOrWhiteSpace(clsid))
                    {
                        return "WARN: brak CLSID w HKCR\\" + DriverProgId + "\\CLSID";
                    }

                    using (RegistryKey inproc = Registry.ClassesRoot.OpenSubKey(
                        @"CLSID\" + clsid + @"\InprocServer32"))
                    {
                        object codeBase = inproc?.GetValue("CodeBase");
                        return "CLSID=" + clsid + "; CodeBase=" + (codeBase ?? "(brak)");
                    }
                }
            }
            catch (Exception ex)
            {
                return "WARN: nie można odczytać rejestracji: " + ex.Message;
            }
        }

        private struct ProcessResult
        {
            public int ExitCode;
            public string Output;
        }

        private static ProcessResult RunProcess(string fileName, string arguments)
        {
            var psi = new ProcessStartInfo(fileName, arguments)
            {
                UseShellExecute = false,
                RedirectStandardOutput = true,
                RedirectStandardError = true,
                CreateNoWindow = true,
            };

            using (var process = Process.Start(psi))
            {
                if (process == null)
                {
                    return new ProcessResult { ExitCode = -1, Output = "Process.Start returned null" };
                }
                string stdout = process.StandardOutput.ReadToEnd();
                string stderr = process.StandardError.ReadToEnd();
                process.WaitForExit();
                return new ProcessResult
                {
                    ExitCode = process.ExitCode,
                    Output = (stdout + Environment.NewLine + stderr).Trim(),
                };
            }
        }

        private static void TryDeleteDirectory(string directory)
        {
            try
            {
                if (Directory.Exists(directory))
                {
                    Directory.Delete(directory, true);
                }
            }
            catch
            {
                // best effort
            }
        }
    }
}
