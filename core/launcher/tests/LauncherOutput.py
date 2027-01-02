import json
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "relinker/relinker/tests"))

from test_guest_intel_trampolines import main_fixture


def picture(color):
    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))
    rows = b"".join(b"\0" + bytes(color) * 4 for _ in range(4))
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", 4, 4, 8, 2, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b"")


def check_conversion(tool, game, icon, banner):
    source, output, launcher = game / "input.elf", game / "out" / "Title.exe", game / "out" / "Title-Launcher.exe"
    source.write_bytes(main_fixture())

    def convert(*options, entry=source, target=output):
        return subprocess.run([str(tool), "--windows", "--skip-sce-module", *options, str(entry), str(target)], capture_output=True, text=True, encoding="utf-8", timeout=30)

    planned = convert("--launcher", "--dry-run-json")
    assert planned.returncode == 0, planned.stderr
    assert [(Path(entry["path"]), entry["kind"]) for entry in json.loads(planned.stdout)["outputs"]] == [(output, "executable"), (launcher, "launcher")]
    assert not output.parent.exists()
    output.parent.mkdir()
    assert convert().returncode == 0 and not launcher.exists()
    plain = output.read_bytes()
    settings = game / "out" / "Title-Launcher.ini"
    settings.write_bytes(b"ANYPS5_OVERLAY=1\n")
    result = convert("--launcher")
    assert result.returncode == 0 and "Launcher: " in result.stdout, result.stderr
    assert output.read_bytes() == plain and settings.read_bytes() == b"ANYPS5_OVERLAY=1\n"
    assert icon in launcher.read_bytes() and banner in launcher.read_bytes()

    clash = game / "Other-Launcher.exe"
    clash.write_bytes(main_fixture())
    result = convert("--launcher", entry=clash, target=game / "Other.exe")
    assert result.returncode == 2 and "would overwrite the input executable" in result.stderr, result.stderr
    assert clash.read_bytes() == main_fixture() and not (game / "Other.exe").exists()


def main():
    relinker, program = (Path(argument).resolve() for argument in sys.argv[1:3])
    with tempfile.TemporaryDirectory(prefix="anyps5-launcher-") as directory:
        work = Path(directory)
        tools = work / "tools"
        game = work / "game \u00e4"
        metadata = game / "sce_sys"
        tools.mkdir()
        metadata.mkdir(parents=True)
        tool = tools / relinker.name
        shutil.copy2(relinker, tool)
        icon, banner = picture((1, 2, 3)), picture((4, 5, 6))
        (metadata / "icon0.png").write_bytes(icon)
        (metadata / "pic0.png").write_bytes(banner)
        (metadata / "param.json").write_text(json.dumps({"titleId": "PPSA00000", "contentVersion": "01.002.003", "localizedParameters": {"defaultLanguage": "en-US", "en-US": {"titleName": "Launcher \u00e4 Title"}}}), encoding="utf-8")
        source, output = game / "eboot.bin", game / "Game.exe"
        source.write_bytes(b"input")
        launcher = game / "Game-Launcher.exe"

        def run(*options):
            return subprocess.run([str(tool), *options, str(source), str(output)], capture_output=True, text=True, encoding="utf-8", timeout=30)

        def refused(message, *options):
            result = run(*options)
            assert result.returncode != 0 and message in result.stderr, (options, result.returncode, result.stderr)
            assert not launcher.exists()

        refused("requires --windows", "--launcher")
        refused("requires --windows", "--launcher-only")
        refused("has no effect with --launcher-only", "--windows", "--launcher-only", "--registry")
        refused("no converted executable", "--windows", "--launcher-only")
        output.write_bytes(b"converted before")
        refused("launcher program is missing", "--windows", "--launcher-only")
        shutil.copy2(program, tools / "anyps5-launcher.exe")
        (metadata / "pic0.png").write_bytes(banner[:40])
        refused("Invalid launcher banner PNG", "--windows", "--launcher-only")
        (metadata / "pic0.png").write_bytes(banner)

        for _ in range(2):
            result = run("--windows", "--launcher-only")
            assert result.returncode == 0, result.stderr
            data = launcher.read_bytes()
            assert icon in data and banner in data
            assert "executable=Game.exe\ntitle=Launcher \u00e4 Title\ntitleId=PPSA00000\nversion=01.002.003\n".encode() in data
        assert source.read_bytes() == b"input" and output.read_bytes() == b"converted before"
        assert (tools / "anyps5-launcher.exe").read_bytes() == program.read_bytes()
        assert sorted(path.name for path in game.iterdir()) == ["Game-Launcher.exe", "Game.exe", "eboot.bin", "sce_sys"]

        check_conversion(tool, game, icon, banner)
        (metadata / "pic0.png").rename(metadata / "pic1.png")
        assert run("--windows", "--launcher-only").returncode == 0 and banner in launcher.read_bytes()
        (game / "app0").mkdir()
        metadata.rename(game / "app0/sce_sys")
        launcher.unlink()
        assert run("--windows", "--launcher-only").returncode == 0
        assert banner in launcher.read_bytes() and b"titleId=PPSA00000" in launcher.read_bytes()
    print("Launcher output tests passed")


if __name__ == "__main__":
    main()
