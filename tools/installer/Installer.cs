// One-click installer and uninstaller for MWR VR (based on Overlord). Built by
// tools/build_installer.py with the .NET Framework csc (no extra runtime on
// Windows 10/11): the Release files are embedded as payload.zip and extracted
// into the Call of Duty: Modern Warfare Remastered folder, found through Steam
// (app 393080) or Battle.net, or picked by the player.
//
// Upgrade safety (ported from the OptiLord installer): every install writes a
// manifest of the files it placed. The next install removes files of the old
// manifest that the new payload no longer ships, so versions never mix. Only
// manifest entries are ever deleted; game files and files the game writes at
// runtime (console.log, profiles, diagnostics) are never touched.
//
// The same source builds the uninstaller (no payload resource). Setup embeds it
// as uninstall.exe, copies it to the game folder and registers it in Windows
// "Installed apps".
//
// Command line:
//   /list <file>                 write detected installs (store<TAB>folder)
//   /silent [/target <folder>] [/noregister]
//                                install without dialogs (exit 0 ok, 2 no game/running,
//                                3 unknown argument). A given /target is never replaced
//                                by a detected folder.
//   /uninstall [/silent] [/target <folder>]
//                                silent uninstall only acts on /target or on the folder
//                                the uninstaller itself lives in, never a detected one.
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.IO.Compression;
using System.Reflection;
using System.Text.RegularExpressions;
using System.Windows.Forms;
using Microsoft.Win32;

static class Installer
{
	const string Title = "OptiLord MWR VR";
	const string LegacyShortcut = "Overlord MWR VR"; // Beta 1-4 desktop shortcut name.
	const string GameFolder = "Call of Duty Modern Warfare Remastered";
	const string GameExe = "h1_sp64_ship.exe";
	const string ManifestName = "mwr-vr-install-manifest.txt";
	const string UninstallerName = "MWR-VR-Uninstall.exe";
	const string UninstallKey = @"Software\Microsoft\Windows\CurrentVersion\Uninstall\MWR-VR";
	// Stale development/debug binaries of earlier mod builds. They are mod-only
	// names (the game never ships them) and would run against the new data.
	static readonly string[] StaleModFiles = { "overlord.pdb", "overlord-debug.exe", "overlord-debug.pdb", "overlord-debug.vrmanifest" };
	// Never deleted or overwritten, whatever a manifest or payload says.
	static readonly string[] ProtectedTopLevel = { GameExe, "players2", "main", "zone", "video", "Data", "steam_api64.dll", ".battle.net" };

	static string Language { get { return System.Globalization.CultureInfo.CurrentUICulture.TwoLetterISOLanguageName; } }
	static string T(string ko, string en, string fr)
	{
		if (Language == "ko") return ko;
		if (Language == "fr") return fr;
		return en;
	}

	static bool HasPayload { get { return Assembly.GetExecutingAssembly().GetManifestResourceInfo("payload.zip") != null; } }

	[STAThread]
	static int Main(string[] args)
	{
		Application.EnableVisualStyles();
		// Unknown switches (for example a shell that rewrote "/target" into a path)
		// stop here instead of falling back to the detected game folder.
		var known = new HashSet<string>(StringComparer.OrdinalIgnoreCase) { "/list", "/silent", "/target", "/uninstall", "/noregister" };
		for (int i = 0; i < args.Length; ++i)
		{
			if (known.Contains(args[i])) { if (args[i].Equals("/target", StringComparison.OrdinalIgnoreCase) || args[i].Equals("/list", StringComparison.OrdinalIgnoreCase)) ++i; continue; }
			return 3;
		}
		var silent = HasArg(args, "/silent");
		var target = ArgValue(args, "/target");
		var register = !HasArg(args, "/noregister");
		// /list <file>: write the detected installs (store<TAB>folder), install nothing.
		if (args.Length > 1 && args[0].Equals("/list", StringComparison.OrdinalIgnoreCase))
		{
			var lines = new List<string>();
			foreach (var i in FindGames()) lines.Add(i.Store + "\t" + i.Folder);
			File.WriteAllLines(args[1], lines.ToArray());
			return 0;
		}
		if (HasArg(args, "/uninstall") || !HasPayload) return Uninstall(silent, target);
		// /silent: install into the detected (or /target) folder without dialogs.
		if (silent)
		{
			try
			{
				string game = target;
				if (game == null) { var found = FindGames(); if (found.Count > 0) game = found[0].Folder; }
				if (!IsGame(game) || GameRunning()) return 2;
				Install(game, false, register);
				return 0;
			}
			catch { return 1; }
		}
		try
		{
			var found = FindGames();
			string game = null;
			if (found.Count == 1)
			{
				if (MessageBox.Show(T("다음 폴더에 설치합니다 (", "Install into (", "Installer dans (") + found[0].Store + "):\n\n" + found[0].Folder +
					T("\n\n다른 폴더를 고르려면 '아니요'를 누르세요.", "\n\nChoose 'No' to pick another folder.", "\n\nChoisissez 'Non' pour sélectionner un autre dossier."),
					Title, MessageBoxButtons.YesNo, MessageBoxIcon.Question) == DialogResult.Yes)
					game = found[0].Folder;
				else game = PickGame();
			}
			else if (found.Count > 1) game = Choose(found);
			else game = PickGame();
			if (game == null) return 1;
			if (!WaitForGameClosed()) return 1;
			Install(game, true, true);
			MessageBox.Show(T("설치가 끝났습니다.\n\n바탕화면의 'MWR VR' 또는 게임 폴더의 overlord.exe로 실행하세요.\n(SteamVR을 먼저 켜 두세요.)",
				"Installed.\n\nStart 'MWR VR' on the desktop or overlord.exe in the game folder.\n(Start SteamVR first.)",
				"Installation terminée.\n\nLancez 'MWR VR' depuis le bureau ou overlord.exe dans le dossier du jeu.\n(Démarrez SteamVR d'abord.)\n\nPour désinstaller : Paramètres > Applications, ou " + UninstallerName + " dans le dossier du jeu."),
				Title, MessageBoxButtons.OK, MessageBoxIcon.Information);
			return 0;
		}
		catch (Exception e)
		{
			MessageBox.Show(T("설치하지 못했습니다:\n\n", "Installation failed:\n\n", "L'installation a échoué :\n\n") + e.Message, Title, MessageBoxButtons.OK, MessageBoxIcon.Error);
			return 1;
		}
	}

	static bool HasArg(string[] args, string name)
	{
		foreach (var a in args) if (a.Equals(name, StringComparison.OrdinalIgnoreCase)) return true;
		return false;
	}

	static string ArgValue(string[] args, string name)
	{
		for (int i = 0; i + 1 < args.Length; ++i)
			if (args[i].Equals(name, StringComparison.OrdinalIgnoreCase)) return Path.GetFullPath(args[i + 1]).TrimEnd('\\');
		return null;
	}

	static bool GameRunning() { return Running("h1_sp64_ship") || Running("overlord") || Running("overlord-debug"); }

	static bool WaitForGameClosed()
	{
		while (GameRunning())
			if (MessageBox.Show(T("게임이 실행 중입니다. 게임을 끄고 '다시 시도'를 누르세요.", "The game is running. Close it and press Retry.",
				"Le jeu est en cours d'exécution. Fermez-le puis cliquez sur 'Réessayer'."),
				Title, MessageBoxButtons.RetryCancel, MessageBoxIcon.Warning) == DialogResult.Cancel) return false;
		return true;
	}

	static bool IsGame(string folder)
	{
		try { return !string.IsNullOrEmpty(folder) && File.Exists(Path.Combine(folder, GameExe)); }
		catch { return false; } // Paths scraped from product.db may be malformed.
	}

	struct Install_ { public string Store, Folder; }

	// Steam first, then Battle.net; one entry per distinct folder.
	static List<Install_> FindGames()
	{
		var result = new List<Install_>();
		Action<string, string> add = (store, folder) =>
		{
			if (!IsGame(folder)) return;
			var full = Path.GetFullPath(folder).TrimEnd('\\');
			foreach (var i in result) if (string.Equals(i.Folder, full, StringComparison.OrdinalIgnoreCase)) return;
			result.Add(new Install_ { Store = store, Folder = full });
		};
		foreach (var folder in SteamFolders()) add("Steam", folder);
		foreach (var folder in BattleNetFolders()) add("Battle.net", folder);
		return result;
	}

	// Battle.net: the uninstall entry Blizzard writes, the agent's product.db
	// install paths, then the default and common library folders on every drive.
	static IEnumerable<string> BattleNetFolders()
	{
		var folders = new List<string>();
		foreach (var hive in new[] { Registry.LocalMachine, Registry.CurrentUser })
			foreach (var key in new[] { @"SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall", @"SOFTWARE\WOW6432Node\Microsoft\Windows\CurrentVersion\Uninstall" })
				using (var root = hive.OpenSubKey(key))
				{
					if (root == null) continue;
					foreach (var name in root.GetSubKeyNames())
						using (var app = root.OpenSubKey(name))
						{
							var display = app == null ? null : app.GetValue("DisplayName") as string;
							var location = app == null ? null : app.GetValue("InstallLocation") as string;
							if (display != null && location != null && display.IndexOf("Modern Warfare Remastered", StringComparison.OrdinalIgnoreCase) >= 0)
								folders.Add(location.Trim('"'));
						}
				}
		try
		{
			var db = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.CommonApplicationData), @"Battle.net\Agent\product.db");
			if (File.Exists(db))
			{
				var text = System.Text.Encoding.UTF8.GetString(File.ReadAllBytes(db));
				foreach (Match m in Regex.Matches(text, @"[A-Za-z]:[\\/][^\x00-\x1f""<>|*?]*?" + Regex.Escape(GameFolder).Replace("\\ ", "[ _]")))
					folders.Add(m.Value.Replace('/', '\\'));
			}
		}
		catch { } // An unreadable agent database only skips this source.
		foreach (var drive in DriveInfo.GetDrives())
		{
			if (drive.DriveType != DriveType.Fixed) continue;
			var d = drive.RootDirectory.FullName;
			foreach (var parent in new[] { @"Program Files (x86)", @"Program Files", @"Games", @"Battle.net", @"Battle.net\Games", @"Blizzard", "" })
				folders.Add(Path.Combine(d, parent, GameFolder));
		}
		return folders;
	}

	// Install folder picked from several detected copies.
	static string Choose(List<Install_> found)
	{
		using (var form = new Form())
		{
			form.Text = Title;form.FormBorderStyle = FormBorderStyle.FixedDialog;form.MaximizeBox = form.MinimizeBox = false;
			form.StartPosition = FormStartPosition.CenterScreen;form.AutoSize = true;form.AutoSizeMode = AutoSizeMode.GrowAndShrink;
			form.Padding = new Padding(12);
			var layout = new FlowLayoutPanel { FlowDirection = FlowDirection.TopDown, AutoSize = true, Dock = DockStyle.Fill };
			layout.Controls.Add(new Label { Text = T("설치할 게임을 고르세요:", "Choose the game to install into:", "Choisissez le jeu où installer :"), AutoSize = true });
			var choices = new List<RadioButton>();
			foreach (var i in found)
			{
				var r = new RadioButton { Text = i.Store + "  —  " + i.Folder, AutoSize = true, Checked = choices.Count == 0 };
				choices.Add(r);layout.Controls.Add(r);
			}
			var buttons = new FlowLayoutPanel { AutoSize = true };
			var ok = new Button { Text = T("설치", "Install", "Installer"), DialogResult = DialogResult.OK, AutoSize = true };
			var other = new Button { Text = T("다른 폴더...", "Other folder...", "Autre dossier..."), DialogResult = DialogResult.Retry, AutoSize = true };
			var cancel = new Button { Text = T("취소", "Cancel", "Annuler"), DialogResult = DialogResult.Cancel, AutoSize = true };
			buttons.Controls.AddRange(new Control[] { ok, other, cancel });
			layout.Controls.Add(buttons);
			form.Controls.Add(layout);form.AcceptButton = ok;form.CancelButton = cancel;
			var answer = form.ShowDialog();
			if (answer == DialogResult.Retry) return PickGame();
			if (answer != DialogResult.OK) return null;
			for (int n = 0; n < choices.Count; ++n) if (choices[n].Checked) return found[n].Folder;
			return null;
		}
	}

	// Steam install path from the registry, then every library in libraryfolders.vdf.
	static IEnumerable<string> SteamFolders()
	{
		var roots = new List<string>();
		foreach (var key in new[] { @"SOFTWARE\WOW6432Node\Valve\Steam", @"SOFTWARE\Valve\Steam" })
			using (var k = Registry.LocalMachine.OpenSubKey(key))
			{
				var p = k == null ? null : k.GetValue("InstallPath") as string;
				if (p != null) roots.Add(p);
			}
		using (var k = Registry.CurrentUser.OpenSubKey(@"Software\Valve\Steam"))
		{
			var p = k == null ? null : k.GetValue("SteamPath") as string;
			if (p != null) roots.Add(p.Replace('/', '\\'));
		}
		var libraries = new List<string>(roots);
		foreach (var root in roots)
		{
			var vdf = Path.Combine(root, @"steamapps\libraryfolders.vdf");
			if (!File.Exists(vdf)) continue;
			foreach (Match m in Regex.Matches(File.ReadAllText(vdf), "\"path\"\\s*\"([^\"]+)\""))
				libraries.Add(m.Groups[1].Value.Replace(@"\\", @"\"));
		}
		var folders = new List<string>();
		foreach (var library in libraries) folders.Add(Path.Combine(library, @"steamapps\common", GameFolder));
		return folders;
	}

	static string PickGame()
	{
		using (var dialog = new FolderBrowserDialog())
		{
			dialog.Description = T("Call of Duty: Modern Warfare Remastered 폴더(" + GameExe + "가 있는 곳)를 고르세요.",
				"Choose the Call of Duty: Modern Warfare Remastered folder (the one with " + GameExe + ").",
				"Choisissez le dossier de Call of Duty: Modern Warfare Remastered (celui qui contient " + GameExe + ").");
			while (dialog.ShowDialog() == DialogResult.OK)
			{
				if (IsGame(dialog.SelectedPath)) return dialog.SelectedPath;
				MessageBox.Show(T(GameExe + "가 없는 폴더입니다.", "That folder has no " + GameExe + ".", "Ce dossier ne contient pas " + GameExe + "."),
					Title, MessageBoxButtons.OK, MessageBoxIcon.Warning);
			}
		}
		return null;
	}

	static bool Running(string name) { return Process.GetProcessesByName(name).Length > 0; }

	// ---- Path safety -------------------------------------------------------

	// A manifest/payload entry must be a plain relative path that stays inside the
	// game folder, does not cross a junction/symlink, and is not a game file.
	static string SafeTarget(string game, string relative)
	{
		if (string.IsNullOrEmpty(relative)) return null;
		var rel = relative.Replace('/', '\\');
		if (rel.StartsWith("\\") || rel.Contains(":") || rel.IndexOfAny(Path.GetInvalidPathChars()) >= 0) return null;
		foreach (var part in rel.Split('\\'))
			if (part.Length == 0 || part == "." || part == ".." || part.EndsWith(".") || part.EndsWith(" ")) return null;
		var top = rel.Split('\\')[0];
		foreach (var p in ProtectedTopLevel) if (top.Equals(p, StringComparison.OrdinalIgnoreCase)) return null;
		var root = Path.GetFullPath(game).TrimEnd('\\') + "\\";
		var full = Path.GetFullPath(Path.Combine(root, rel));
		if (!full.StartsWith(root, StringComparison.OrdinalIgnoreCase)) return null;
		// Reject any existing reparse point between the game folder and the file. The
		// game folder itself may be a junction (moved Steam libraries); only the mod's
		// own subfolders are checked.
		var dir = Path.GetDirectoryName(full);
		while (dir != null && dir.Length >= root.Length - 1)
		{
			if (string.Equals(dir.TrimEnd('\\') + "\\", root, StringComparison.OrdinalIgnoreCase)) break;
			if (Directory.Exists(dir) && (File.GetAttributes(dir) & FileAttributes.ReparsePoint) != 0) return null;
			dir = Path.GetDirectoryName(dir);
		}
		if (File.Exists(full) && (File.GetAttributes(full) & FileAttributes.ReparsePoint) != 0) return null;
		return full;
	}

	static List<string> ReadManifest(string game)
	{
		var list = new List<string>();
		var path = Path.Combine(game, ManifestName);
		if (!File.Exists(path)) return list;
		foreach (var line in File.ReadAllLines(path))
		{
			var l = line.Trim();
			if (l.Length > 0 && !l.StartsWith("#")) list.Add(l.Replace('\\', '/'));
		}
		return list;
	}

	static void DeleteFileQuietly(string full)
	{
		try
		{
			if (!File.Exists(full)) return;
			File.SetAttributes(full, FileAttributes.Normal);
			File.Delete(full);
		}
		catch { } // A locked leftover never blocks the install; it is retried next time.
	}

	// Removes directories that became empty, deepest first, never the game folder.
	static void PruneEmptyDirectories(string game, IEnumerable<string> relatives)
	{
		var root = Path.GetFullPath(game).TrimEnd('\\');
		var dirs = new SortedSet<string>(StringComparer.OrdinalIgnoreCase);
		foreach (var rel in relatives)
		{
			var full = SafeTarget(game, rel);
			if (full == null) continue;
			for (var d = Path.GetDirectoryName(full); d != null && d.Length > root.Length; d = Path.GetDirectoryName(d)) dirs.Add(d);
		}
		var ordered = new List<string>(dirs);
		ordered.Sort((a, b) => b.Length.CompareTo(a.Length));
		foreach (var d in ordered)
			try { if (Directory.Exists(d) && Directory.GetFileSystemEntries(d).Length == 0) Directory.Delete(d); } catch { }
	}

	// ---- Install -----------------------------------------------------------

	static void Install(string game, bool shortcut, bool register)
	{
		game = Path.GetFullPath(game).TrimEnd('\\');
		var installed = new List<string>();
		using (var stream = Assembly.GetExecutingAssembly().GetManifestResourceStream("payload.zip"))
		using (var zip = new ZipArchive(stream, ZipArchiveMode.Read))
		{
			var shipped = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
			foreach (var entry in zip.Entries)
				if (!entry.FullName.EndsWith("/")) shipped.Add(entry.FullName.Replace('\\', '/'));

			// 1. Remove what the previous version installed and this one no longer ships.
			var previous = ReadManifest(game);
			foreach (var rel in previous)
				if (!shipped.Contains(rel))
				{
					var full = SafeTarget(game, rel);
					if (full != null) DeleteFileQuietly(full);
				}
			PruneEmptyDirectories(game, previous);
			foreach (var name in StaleModFiles) DeleteFileQuietly(Path.Combine(game, name));

			// 2. Extract each file next to its target, then swap it in.
			foreach (var entry in zip.Entries)
			{
				if (entry.FullName.EndsWith("/")) continue;
				var rel = entry.FullName.Replace('\\', '/');
				var target = SafeTarget(game, rel);
				if (target == null) throw new IOException("bad payload path: " + entry.FullName);
				Directory.CreateDirectory(Path.GetDirectoryName(target));
				var temp = target + ".mwrvr-tmp";
				entry.ExtractToFile(temp, true);
				if (File.Exists(target)) { File.SetAttributes(target, FileAttributes.Normal); File.Delete(target); }
				File.Move(temp, target);
				installed.Add(rel);
			}
		}

		// 3. Uninstaller and manifest (the uninstaller lists itself).
		var uninstaller = Path.Combine(game, UninstallerName);
		using (var stream = Assembly.GetExecutingAssembly().GetManifestResourceStream("uninstall.exe"))
			if (stream != null)
			{
				using (var file = File.Create(uninstaller)) stream.CopyTo(file);
				installed.Add(UninstallerName);
			}
		var lines = new List<string> { "# MWR VR install manifest " + Version() + " — files removed by the next install or uninstall" };
		lines.AddRange(installed);
		File.WriteAllLines(Path.Combine(game, ManifestName), lines.ToArray());

		if (shortcut) Shortcut(game);
		if (register && File.Exists(uninstaller)) Register(game, uninstaller);
	}

	static string Version()
	{
		using (var stream = Assembly.GetExecutingAssembly().GetManifestResourceStream("version.txt"))
		{
			if (stream == null) return "";
			using (var reader = new StreamReader(stream)) return reader.ReadToEnd().Trim();
		}
	}

	static void Register(string game, string uninstaller)
	{
		try
		{
			using (var key = Registry.CurrentUser.CreateSubKey(UninstallKey))
			{
				key.SetValue("DisplayName", Title);
				key.SetValue("DisplayVersion", Version());
				key.SetValue("Publisher", "MWR VR (Overlord port)");
				key.SetValue("InstallLocation", game);
				key.SetValue("DisplayIcon", Path.Combine(game, "overlord.exe") + ",0");
				key.SetValue("UninstallString", "\"" + uninstaller + "\" /uninstall");
				key.SetValue("QuietUninstallString", "\"" + uninstaller + "\" /uninstall /silent");
				key.SetValue("NoModify", 1, RegistryValueKind.DWord);
				key.SetValue("NoRepair", 1, RegistryValueKind.DWord);
			}
		}
		catch { } // A missing Apps entry never fails the install; the uninstaller stays in the game folder.
	}

	static void Shortcut(string game)
	{
		try
		{
			var desktop = Environment.GetFolderPath(Environment.SpecialFolder.DesktopDirectory);
			// Replace the shortcut left by installs before the rename.
			var legacy = Path.Combine(desktop, LegacyShortcut + ".lnk");
			try { if (File.Exists(legacy)) File.Delete(legacy); } catch { }
			var shell = Activator.CreateInstance(Type.GetTypeFromProgID("WScript.Shell"));
			var link = shell.GetType().InvokeMember("CreateShortcut", BindingFlags.InvokeMethod, null, shell,
				new object[] { Path.Combine(desktop, Title + ".lnk") });
			Action<string, object> set = (name, value) => link.GetType().InvokeMember(name, BindingFlags.SetProperty, null, link, new[] { value });
			set("TargetPath", Path.Combine(game, "overlord.exe"));
			set("WorkingDirectory", game);
			set("IconLocation", Path.Combine(game, "overlord.exe") + ",0");
			link.GetType().InvokeMember("Save", BindingFlags.InvokeMethod, null, link, null);
		}
		catch { } // A missing shortcut never fails the install.
	}

	// ---- Uninstall ---------------------------------------------------------

	static int Uninstall(bool silent, string target)
	{
		try
		{
			// The uninstaller normally lives in the game folder it removes.
			var game = target;
			if (game == null)
			{
				var self = Path.GetDirectoryName(Assembly.GetExecutingAssembly().Location);
				if (IsGame(self) && File.Exists(Path.Combine(self, ManifestName))) game = self;
			}
			if (game == null && !silent)
				foreach (var i in FindGames())
					if (File.Exists(Path.Combine(i.Folder, ManifestName))) { game = i.Folder; break; }
			if (game == null || !File.Exists(Path.Combine(game, ManifestName)))
			{
				if (!silent)
					MessageBox.Show(T("설치된 MWR VR을 찾지 못했습니다.", "No MWR VR installation was found.", "Aucune installation de MWR VR n'a été trouvée."),
						Title, MessageBoxButtons.OK, MessageBoxIcon.Information);
				return 2;
			}
			game = Path.GetFullPath(game).TrimEnd('\\');
			if (silent) { if (GameRunning()) return 2; }
			else
			{
				if (MessageBox.Show(T("MWR VR을 제거합니다:\n\n", "Remove MWR VR from:\n\n", "Désinstaller MWR VR de :\n\n") + game +
					T("\n\n게임 파일과 저장 데이터는 그대로 유지됩니다.", "\n\nGame files and saves are kept.", "\n\nLes fichiers du jeu et les sauvegardes sont conservés."),
					Title, MessageBoxButtons.YesNo, MessageBoxIcon.Question) != DialogResult.Yes) return 1;
				if (!WaitForGameClosed()) return 1;
			}

			var manifest = ReadManifest(game);
			var selfPath = Path.GetFullPath(Assembly.GetExecutingAssembly().Location);
			bool deleteSelfLater = false;
			foreach (var rel in manifest)
			{
				var full = SafeTarget(game, rel);
				if (full == null) continue;
				if (string.Equals(full, selfPath, StringComparison.OrdinalIgnoreCase)) { deleteSelfLater = true; continue; }
				DeleteFileQuietly(full);
			}
			PruneEmptyDirectories(game, manifest);
			DeleteFileQuietly(Path.Combine(game, ManifestName));
			try
			{
				// Only the Apps entry that belongs to this folder.
				string location = null;
				using (var key = Registry.CurrentUser.OpenSubKey(UninstallKey))
					if (key != null) location = key.GetValue("InstallLocation") as string;
				if (location != null && string.Equals(Path.GetFullPath(location).TrimEnd('\\'), game, StringComparison.OrdinalIgnoreCase))
					Registry.CurrentUser.DeleteSubKeyTree(UninstallKey, false);
			}
			catch { }
			try
			{
				// Only the shortcut that starts this folder's overlord.exe.
				var link = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.DesktopDirectory), Title + ".lnk");
				if (File.Exists(link))
				{
					var shell = Activator.CreateInstance(Type.GetTypeFromProgID("WScript.Shell"));
					var lnk = shell.GetType().InvokeMember("CreateShortcut", BindingFlags.InvokeMethod, null, shell, new object[] { link });
					var targetPath = lnk.GetType().InvokeMember("TargetPath", BindingFlags.GetProperty, null, lnk, null) as string;
					if (string.Equals(targetPath, Path.Combine(game, "overlord.exe"), StringComparison.OrdinalIgnoreCase)) File.Delete(link);
				}
			}
			catch { }
			// A running executable cannot delete itself: a hidden cmd removes it after exit.
			if (deleteSelfLater)
			{
				var cmd = Path.Combine(Environment.SystemDirectory, "cmd.exe");
				Process.Start(new ProcessStartInfo(cmd, "/c ping -n 3 127.0.0.1 >nul & del /f /q \"" + selfPath + "\"")
					{ CreateNoWindow = true, UseShellExecute = false, WindowStyle = ProcessWindowStyle.Hidden });
			}
			if (!silent)
				MessageBox.Show(T("MWR VR을 제거했습니다.", "MWR VR was removed.", "MWR VR a été désinstallé."),
					Title, MessageBoxButtons.OK, MessageBoxIcon.Information);
			return 0;
		}
		catch (Exception e)
		{
			if (!silent)
				MessageBox.Show(T("제거하지 못했습니다:\n\n", "Uninstall failed:\n\n", "La désinstallation a échoué :\n\n") + e.Message,
					Title, MessageBoxButtons.OK, MessageBoxIcon.Error);
			return 1;
		}
	}
}
