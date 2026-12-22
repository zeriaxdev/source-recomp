"""setup.sh without running it: syntax, --help and option errors (all before any check)."""
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / 'tools'))
import games  # noqa: E402


def run_setup(*args, setup=ROOT / 'setup.sh'):
    return subprocess.run(['bash', str(setup), *args], capture_output=True, text=True)


class SetupScriptTests(unittest.TestCase):
    def test_scripts_parse(self):
        for script in ('setup.sh', 'uninstall.sh', 'tools/ios_device.sh'):
            self.assertEqual(subprocess.run(['bash', '-n', str(ROOT / script)]).returncode, 0, script)

    def test_help_prints_usage_only(self):
        for flag in ('-h', '--help'):
            result = subprocess.run(['bash', str(ROOT / 'setup.sh'), flag], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn('usage: ./setup.sh', result.stdout)
            self.assertNotIn('set -e', result.stdout)
            self.assertNotIn('#', result.stdout.splitlines()[0])

    def test_unknown_option_exits_2(self):
        result = subprocess.run(['bash', str(ROOT / 'setup.sh'), '--bogus'], capture_output=True, text=True)
        self.assertEqual(result.returncode, 2)
        self.assertIn('unknown option --bogus', result.stderr)

    def test_game_option_errors(self):
        for args, message in ((['--game'], '--game needs a value'),
                              (['--game', 'quake'], 'unknown game quake'),
                              (['--game=quake'], 'unknown game quake'),
                              (['--game', 'all', '/a'], 'paths are for one game'),
                              (['--game', 'hl2', '--puzzle-maker'], '--puzzle-maker is for Portal 2'),
                              (['--game', 'mel', '--puzzle-maker'], '--puzzle-maker is for Portal 2'),
                              (['--game', 'l4d2', '--puzzle-maker'], '--puzzle-maker is for Portal 2'),
                              (['--game', 'mel', '--ios'], '--ios is not yet supported for Portal Stories: Mel'),
                              (['--game', 'l4d2', '--ios'], '--ios is not yet supported for Portal Stories: Mel'),
                              (['/a', '/b', '/c'], 'too many arguments')):
            result = run_setup(*args)
            self.assertEqual(result.returncode, 2, args)
            self.assertIn(message, result.stderr, args)


class GameDetectionTests(unittest.TestCase):
    """setup.sh --detect against a fake home (Steam folders) and a copy of the repository."""

    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.tmp = Path(directory.name).resolve()
        self.repo = self.tmp / 'repo'
        (self.repo / 'tools').mkdir(parents=True)
        shutil.copy(ROOT / 'setup.sh', self.repo / 'setup.sh')
        for name in ('games.py', 'localconfig.py'):
            shutil.copy(ROOT / 'tools' / name, self.repo / 'tools' / name)
        self.home = self.tmp / 'home'
        self.steam = self.home / 'Library/Application Support/Steam'

    def touch(self, *paths):
        for path in paths:
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(b'')

    def install_portal2(self, depot=True):
        game = self.steam / 'steamapps/common/Portal 2'
        self.touch(game / 'portal2/pak01_dir.vpk', game / 'platform/x')
        item = game / 'portal2_dlc2/scripts/editoritems.txt'
        self.touch(item)
        item.write_text('"ItemData" {}')
        if depot:
            linux = self.steam / 'steamapps/content/app_620/depot_661'
            self.touch(linux / 'bin/linux32/engine.so', linux / 'portal2/bin/linux32/server.so')
        return game

    def install_portal1(self, depot=True):
        game = self.steam / 'steamapps/common/Portal'
        self.touch(game / 'portal/gameinfo.txt', game / 'platform/x')
        if depot:
            linux = self.steam / 'steamapps/content/app_400/depot_404'
            self.touch(linux / 'hl2_linux', linux / 'bin/engine.so', linux / 'portal/bin/server.so',
                       linux / 'bin/shaderapivk.so')
        return game

    def install_hl2(self, depot=True):
        game = self.steam / 'steamapps/common/Half-Life 2'
        self.touch(game / 'hl2/hl2_pak_dir.vpk', game / 'hl2_complete/gameinfo.txt', game / 'platform/x')
        if depot:
            linux = self.steam / 'steamapps/content/app_220/depot_224'
            self.touch(linux / 'hl2_linux', linux / 'bin/engine.so', linux / 'hl2_complete/bin/server.so')
        return game

    def install_mel(self, depot=True, data_depot_only=False):
        if data_depot_only:   # download_depot 317400 317401: portal_stories/ only
            game = self.steam / 'steamapps/content/app_317400/depot_317401'
            self.touch(game / 'portal_stories/gameinfo.txt', game / 'portal_stories/bin/server.so')
        else:                 # Steam install: also portal2/, portal2_dlc2/ and platform/
            game = self.steam / 'steamapps/common/Portal Stories Mel'
            self.touch(game / 'portal_stories/gameinfo.txt', game / 'portal_stories/bin/server.so',
                       game / 'platform/x', game / 'portal2/x', game / 'portal2_dlc2/x')
        if depot:
            linux = self.steam / 'steamapps/content/app_317400/depot_317404'
            self.touch(linux / 'portal2_linux', linux / 'bin/engine.so', linux / 'bin/shaderapivk.so')
        return game

    def install_l4d2(self, depot=True):
        game = self.steam / 'steamapps/common/Left 4 Dead 2'
        self.touch(game / 'left4dead2/gameinfo.txt', game / 'left4dead2/pak01_dir.vpk', game / 'platform/x')
        if depot:
            linux = self.steam / 'steamapps/content/app_550/depot_554'
            self.touch(linux / 'hl2_linux', linux / 'bin/engine.so', linux / 'left4dead2/bin/server.so',
                       linux / 'bin/shaderapivk.so')
        return game

    def detect(self, *args, config=None):
        if config is not None:
            (self.repo / 'config').mkdir(exist_ok=True)
            (self.repo / 'config/local.json').write_text(json.dumps(config))
        env = {k: v for k, v in os.environ.items() if not k.startswith('P2_')}
        env['HOME'] = str(self.home)
        return subprocess.run(['bash', str(self.repo / 'setup.sh'), '--detect', *args],
                              capture_output=True, text=True, env=env)

    def assert_builds(self, result, games_line):
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.strip().splitlines()[-1], f'would build: {games_line}')

    def test_portal2_alone_stays_the_default(self):
        self.install_portal2()
        self.assert_builds(self.detect(), 'portal2')

    def test_incomplete_portal2_data_is_reported_before_building(self):
        game = self.install_portal2()
        item = game / 'portal2_dlc2/scripts/editoritems.txt'
        for contents in (None, ''):
            if contents is None:
                item.unlink()
            else:
                item.write_text(contents)
            result = self.detect('--game', 'portal2')
            self.assertEqual(result.returncode, 1)
            self.assertIn(str(item), result.stderr)
            self.assertIn('download_depot 620 621', result.stderr)

    def test_complete_depot_wins_over_incomplete_config_and_steam_folder(self):
        game = self.install_portal2()
        depot = self.steam / 'steamapps/content/app_620/depot_621'
        shutil.copytree(game, depot)
        (game / 'portal2_dlc2/scripts/editoritems.txt').unlink()
        result = self.detect(config={'game_root': str(game)})
        self.assert_builds(result, 'portal2')
        self.assertIn(f'game data:      {depot}', result.stdout)
        # An explicit user selection is diagnosed, not silently replaced.
        result = self.detect('--game', 'portal2', str(game))
        self.assertEqual(result.returncode, 1)
        self.assertIn('incomplete', result.stderr)

    def test_incomplete_portal2_does_not_block_hl2(self):
        game = self.install_portal2()
        (game / 'portal2_dlc2/scripts/editoritems.txt').unlink()
        self.install_hl2()
        result = self.detect()
        self.assert_builds(result, 'hl2')
        self.assertIn('Portal 2 skipped: incomplete game data', result.stderr)

    def test_every_installed_game_is_built(self):
        self.install_portal2()
        self.install_hl2()
        self.install_portal1()
        self.install_mel()
        self.install_l4d2()
        self.assert_builds(self.detect(), 'portal2 hl2 portal1 mel l4d2')
        self.assert_builds(self.detect('--game', 'all'), 'portal2 hl2 portal1 mel l4d2')
        self.assert_builds(self.detect('--game', 'hl2'), 'hl2')
        self.assert_builds(self.detect('--game', 'portal1'), 'portal1')
        self.assert_builds(self.detect('--game', 'mel'), 'mel')
        self.assert_builds(self.detect('--game', 'l4d2'), 'l4d2')

    def test_mel_alone_is_built(self):
        self.install_mel()
        self.assert_builds(self.detect(), 'mel')
        game = self.steam / 'steamapps/common/Portal Stories Mel'
        linux = self.steam / 'steamapps/content/app_317400/depot_317404'
        self.assert_builds(self.detect(str(game), str(linux)), 'mel')

    def test_mel_data_depot_takes_the_shared_folders_from_portal2(self):
        portal2 = self.install_portal2(depot=False)
        self.install_mel(data_depot_only=True)
        result = self.detect('--game', 'mel')
        self.assert_builds(result, 'mel')
        self.assertIn(f'portal2 portal2_dlc2 platform from Portal 2: {portal2}', result.stdout)

    def test_mel_data_depot_without_portal2_says_what_to_install(self):
        self.install_mel(data_depot_only=True)
        result = self.detect('--game', 'mel')
        self.assertEqual(result.returncode, 1)
        self.assertIn('has no portal2 portal2_dlc2 platform folder', result.stderr)
        self.assertIn('install Portal 2 with Steam', result.stderr)

    def mel_functions(self, call, *args):
        """Runs `call` with setup.sh's Mel folder functions, against the fake home."""
        text = (self.repo / 'setup.sh').read_text()
        functions = ''.join(
            re.search(rf'^{name}\(\) {{.*?^}}\n', text, re.M | re.S)[0]
            for name in ('portal2_data_ready', 'mel_missing_dirs', 'portal2_data_dir', 'compose_mel_root',
                         'mel_source_dir'))
        script = ('set -euo pipefail\nMEL_SHARED_DIRS=(portal2 portal2_dlc2 platform)\n'
                  'die() { echo "error: $*" >&2; exit 1; }\n'
                  + re.search(r'^MEL_LINKS=.*\n', text, re.M)[0] +
                  'config_get() { :; }\nfind_depot() { :; }\n' + functions + call + '\n')
        env = dict(os.environ, HOME=str(self.home), STEAM_SUPPORT=str(self.steam))
        return subprocess.run(['bash', '-c', script, 'mel', *map(str, args)], capture_output=True, text=True, env=env)

    def test_mel_links_are_remade_from_the_real_folder(self):
        portal2 = self.install_portal2(depot=False)
        mel = self.install_mel(depot=False, data_depot_only=True)
        links = self.home / 'Library/Application Support/Portal Stories Mel Natif/game-links'
        result = self.mel_functions('compose_mel_root "$1"', mel)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(os.readlink(links / 'portal_stories'), str(mel / 'portal_stories'))
        for name in ('portal2', 'portal2_dlc2', 'platform'):
            self.assertEqual(os.readlink(links / name), str(portal2 / name))
        # A broken Portal 2 link, and a file that is not ours: only links are replaced.
        (links / 'platform').unlink()
        (links / 'platform').symlink_to(self.tmp / 'gone')
        (links / 'note.txt').write_text('kept')
        result = self.mel_functions('compose_mel_root "$1"', mel)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(os.readlink(links / 'platform'), str(portal2 / 'platform'))
        self.assertEqual(os.readlink(links / 'portal_stories'), str(mel / 'portal_stories'))
        self.assertEqual((links / 'note.txt').read_text(), 'kept')
        self.assertTrue((mel / 'portal_stories/gameinfo.txt').exists())
        # Portal 2 gone: an error, and the existing links are left alone.
        shutil.rmtree(portal2)
        self.assertEqual(self.mel_functions('compose_mel_root "$1"', mel).returncode, 1)
        self.assertEqual(os.readlink(links / 'portal_stories'), str(mel / 'portal_stories'))

    def test_a_folder_of_links_in_the_config_leads_back_to_mel(self):
        # An earlier version of setup.sh recorded deps/mel-game-root as game_root.
        self.install_portal2(depot=False)
        mel = self.install_mel(data_depot_only=True)
        old = self.repo / 'deps/mel-game-root'
        old.mkdir(parents=True)
        (old / 'portal_stories').symlink_to(mel / 'portal_stories')
        (old / 'platform').symlink_to(self.tmp / 'gone')
        self.assertEqual(self.mel_functions('mel_source_dir "$1"', old).stdout.strip(), str(mel))
        self.assertEqual(self.mel_functions('mel_source_dir "$1"', mel).stdout.strip(), str(mel))
        result = self.detect('--game', 'mel', config={'games': {'mel': {'game_root': str(old)}}})
        self.assert_builds(result, 'mel')
        self.assertIn(f'game data:      {mel}\n', result.stdout)

    def test_mel_outside_steam_is_found_after_its_links_are_gone(self):
        # config_get gives game_links for game_root: once the links folder is gone,
        # the real folder that config/local.json keeps must still be found.
        self.install_portal2(depot=False)
        mel = self.tmp / 'elsewhere/Portal Stories Mel'
        self.touch(mel / 'portal_stories/gameinfo.txt', mel / 'portal_stories/bin/server.so',
                   mel / 'platform/x', mel / 'portal2/x', mel / 'portal2_dlc2/x')
        linux = self.steam / 'steamapps/content/app_317400/depot_317404'
        self.touch(linux / 'portal2_linux', linux / 'bin/engine.so', linux / 'bin/shaderapivk.so')
        links = self.home / 'Library/Application Support/Portal Stories Mel Natif/game-links'
        result = self.detect('--game', 'mel', config={'games': {'mel': {'game_root': str(mel), 'game_links': str(links)}}})
        self.assert_builds(result, 'mel')
        self.assertIn(f'game data:      {mel}\n', result.stdout)

    def test_mel_without_portal2_data_does_not_stop_hl2(self):
        self.install_hl2()
        self.install_mel(data_depot_only=True)
        result = self.detect()
        self.assert_builds(result, 'hl2')
        self.assertIn('Portal Stories: Mel skipped', result.stderr)
        self.assertIn('Install Portal 2 with Steam', result.stderr)

    def test_debian_libraries_fall_back_to_the_next_mirror(self):
        # Fake .deb packages served from a local folder: the first URL is missing,
        # the second (the dated snapshot.debian.org copy in setup.sh) has them.
        mirror = self.tmp / 'mirror'
        specs = []
        for deb, lib in (('libstdc++6_test_i386.deb', 'libstdc++.so.6'), ('libgcc-s1_test_i386.deb', 'libgcc_s.so.1')):
            work = self.tmp / ('pkg-' + lib)
            self.touch(work / 'data/usr/lib/i386-linux-gnu' / lib)
            (work / 'data/usr/lib/i386-linux-gnu' / lib).write_text(lib)
            subprocess.run(['tar', '-cJf', str(work / 'data.tar.xz'), '-C', str(work / 'data'), '.'], check=True)
            mirror.mkdir(exist_ok=True)
            subprocess.run(['ar', 'qS', str(mirror / deb), 'data.tar.xz'], cwd=work, check=True, capture_output=True)
            sha = subprocess.run(['shasum', '-a', '256', str(mirror / deb)], capture_output=True, text=True,
                                 check=True).stdout.split()[0]
            specs.append((deb, sha))
        text = (self.repo / 'setup.sh').read_text()
        function = re.search(r'^fetch_debian_i386\(\) {.*?^}\n', text, re.M | re.S)[0]
        script = ('step() { :; }\nneed() { :; }\nwarn() { echo "warning: $*" >&2; }\n'
                  'die() { echo "error: $*" >&2; exit 1; }\nconfig_get() { :; }\n'
                  f'DEBIAN_GCC10_URLS=("file://{self.tmp}/missing" "file://{mirror}")\n'
                  f'DEBIAN_LIBSTDCXX_DEB={specs[0][0]}\nDEBIAN_LIBSTDCXX_SHA256={specs[0][1]}\n'
                  f'DEBIAN_LIBGCC_DEB={specs[1][0]}\nDEBIAN_LIBGCC_SHA256={specs[1][1]}\n'
                  + function + 'fetch_debian_i386\necho "$SYSTEM_LIB_DIR"\n')
        env = dict(os.environ, DEPS=str(self.tmp / 'deps'), REPO=str(self.repo))
        result = subprocess.run(['bash', '-c', script], capture_output=True, text=True, env=env)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('could not download file://', result.stderr)
        lib_dir = Path(result.stdout.strip())
        self.assertEqual((lib_dir / 'libstdc++.so.6').read_text(), 'libstdc++.so.6')
        self.assertEqual((lib_dir / 'libgcc_s.so.1').read_text(), 'libgcc_s.so.1')
        self.assertIn('snapshot.debian.org/archive/debian/', text)

    def test_portal1_alone_is_built(self):
        self.install_portal1()
        self.assert_builds(self.detect(), 'portal1')
        # A folder with portal/ and platform/ is Portal 1 without --game.
        game = self.steam / 'steamapps/common/Portal'
        linux = self.steam / 'steamapps/content/app_400/depot_404'
        self.assert_builds(self.detect(str(game), str(linux)), 'portal1')

    def test_portal1_data_depot_is_found_without_a_steam_install(self):
        installed = self.install_portal1()
        depot = self.steam / 'steamapps/content/app_400/depot_401'
        shutil.move(str(installed), str(depot))
        result = self.detect('--game', 'portal1')
        self.assert_builds(result, 'portal1')
        self.assertIn(f'game data:      {depot}', result.stdout)

    def test_old_portal_linux_build_is_refused_with_a_clear_message(self):
        # A June 2013 Linux build: shaderapidx9, a 5 KB hl2_linux, no shaderapivk.
        # setup.sh must refuse it (elfprep used to end in a traceback).
        game = self.steam / 'steamapps/common/Portal'
        self.touch(game / 'portal/gameinfo.txt', game / 'platform/x')
        old = self.tmp / 'portal-linux-2013'
        self.touch(old / 'hl2_linux', old / 'bin/engine.so', old / 'portal/bin/server.so',
                   old / 'bin/shaderapidx9.so')
        result = self.detect('--game', 'portal1', str(game), str(old))
        self.assertEqual(result.returncode, 1)
        self.assertNotIn('Traceback', result.stderr)
        self.assertIn('old Portal Linux build', result.stderr)
        self.assertIn('download_depot 400 404', result.stderr)
        # Found by name, an old depot is not accepted either (skipped with the hint).
        shutil.move(str(old), str(self.steam / 'steamapps/content/app_400/depot_404'))
        result = self.detect()
        self.assertEqual(result.returncode, 1)
        self.assertNotIn('Traceback', result.stderr)
        self.assertIn('download_depot 400 404', result.stderr)

    def test_portal1_missing_data_explains_the_data_download(self):
        result = self.detect('--game', 'portal1')
        self.assertEqual(result.returncode, 1)
        self.assertIn('download_depot 400 401', result.stderr)

    def test_portal1_without_linux_binaries_is_skipped_with_a_hint(self):
        self.install_portal1(depot=False)
        self.install_portal2()
        self.install_hl2()
        result = self.detect()
        self.assert_builds(result, 'portal2 hl2')
        self.assertIn('download_depot 400 404', result.stderr)
        result = self.detect('--game', 'all')
        self.assertEqual(result.returncode, 1)
        self.assertIn("Portal's Linux binaries not found", result.stderr)

    def test_game_without_linux_binaries_is_skipped_with_a_hint(self):
        # Many Portal 2 players have HL2 in Steam: that must not stop Portal 2.
        self.install_portal2()
        self.install_hl2(depot=False)
        result = self.detect()
        self.assert_builds(result, 'portal2')
        self.assertIn('download_depot 220 224', result.stderr)
        result = self.detect('--game', 'all')
        self.assertEqual(result.returncode, 1)
        self.assertIn("Half-Life 2's Linux binaries not found", result.stderr)

    def test_only_game_without_linux_binaries_says_what_to_fetch(self):
        self.install_hl2(depot=False)
        result = self.detect()
        self.assertEqual(result.returncode, 1)
        self.assertIn('download_depot 220 224', result.stderr)

    def test_leftover_portal2_folder_does_not_stop_hl2(self):
        # Steam on a Mac can keep steamapps/common/Portal 2 with only an empty
        # portal2/ folder (no macOS version any more): it is not an install.
        self.touch(self.steam / 'steamapps/common/Portal 2/portal2/.keep')
        linux = self.steam / 'steamapps/content/app_620/depot_661'   # depot fetched earlier
        self.touch(linux / 'bin/linux32/engine.so', linux / 'portal2/bin/linux32/server.so')
        self.install_hl2()
        self.assert_builds(self.detect(), 'hl2')

    def test_partial_depot_does_not_stop_the_other_game(self):
        game = self.install_portal2(depot=False)
        self.touch(self.steam / 'steamapps/content/app_620/depot_661/bin/linux32/engine.so')   # interrupted download
        self.install_hl2()
        result = self.detect()
        self.assert_builds(result, 'hl2')
        self.assertIn('download_depot 620 661', result.stderr)
        self.assertTrue(game.is_dir())

    def test_nothing_found(self):
        result = self.detect()
        self.assertEqual(result.returncode, 1)
        self.assertIn('no game found', result.stderr)

    def test_hl2_data_depot_is_found_without_a_steam_install(self):
        installed = self.install_hl2()
        depot = self.steam / 'steamapps/content/app_220/depot_221'
        shutil.move(str(installed), str(depot))
        # A leftover Steam folder and stale config must not hide the data depot.
        self.touch(installed / 'hl2_complete/.keep')
        config = {'games': {'hl2': {'game_root': str(self.tmp / 'missing')}}}
        for args in ((), ('--game', 'hl2')):
            result = self.detect(*args, config=config)
            self.assert_builds(result, 'hl2')
            self.assertIn(f'game data:      {depot}', result.stdout)

    def test_hl2_steam_install_still_takes_priority_over_data_depot(self):
        installed = self.install_hl2()
        depot = self.steam / 'steamapps/content/app_220/depot_221'
        shutil.copytree(installed, depot)
        result = self.detect('--game', 'hl2')
        self.assert_builds(result, 'hl2')
        self.assertIn(f'game data:      {installed}', result.stdout)

    def test_hl2_without_the_episodes_builds_with_a_warning(self):
        # download_depot 220 221 has no episodic/ or ep2/ (issue #59).
        game = self.install_hl2()
        result = self.detect('--game', 'hl2')
        self.assert_builds(result, 'hl2')
        self.assertIn('warning:', result.stderr)
        self.assertIn('Episode One and Episode Two will not start', result.stderr)
        self.assertIn(f'./setup.sh --game hl2 "{game}"', result.stderr)   # a saved depot_221 would win otherwise
        # Empty folders or one episode alone are not enough.
        self.touch(game / 'episodic/ep1_pak_dir.vpk', game / 'ep2/x')
        self.assertIn('will not start', self.detect('--game', 'hl2').stderr)
        self.touch(game / 'ep2/ep2_pak_dir.vpk')
        result = self.detect('--game', 'hl2')
        self.assert_builds(result, 'hl2')
        self.assertNotIn('will not start', result.stderr)

    def test_missing_hl2_data_explains_the_data_download(self):
        result = self.detect('--game', 'hl2')
        self.assertEqual(result.returncode, 1)
        self.assertIn('download_depot 220 221', result.stderr)
        self.assertIn('Depot download complete', result.stderr)
        self.assertIn('Episode One and Episode Two need the Steam install', result.stderr)

    def test_adding_a_game_to_a_configured_checkout(self):
        # No refusal any more: a Portal 2 checkout takes Half-Life 2 beside it.
        portal2 = self.install_portal2(depot=False)
        hl2 = self.install_hl2()
        config = {'game_root': str(portal2), 'linux_root': str(self.tmp / 'depot_661')}
        self.assert_builds(self.detect('--game', 'hl2', config=config), 'hl2')

    def test_configured_games_are_found_outside_steam(self):
        elsewhere = self.tmp / 'elsewhere'
        game, linux = elsewhere / 'Half-Life 2', elsewhere / 'depot_224'
        self.touch(game / 'hl2/hl2_pak_dir.vpk', game / 'hl2_complete/gameinfo.txt', game / 'platform/x',
                   linux / 'hl2_linux', linux / 'bin/engine.so', linux / 'hl2_complete/bin/server.so')
        section = {'game_root': str(game), 'linux_root': str(linux)}
        self.assert_builds(self.detect(config={'games': {'hl2': section}}), 'hl2')
        # An older single-game HL2 config: its keys at the top level.
        self.assert_builds(self.detect(config=dict(section, game='hl2')), 'hl2')
        # Paths without --game: a folder with hl2_complete/ is Half-Life 2.
        self.assert_builds(self.detect(str(game), str(linux), config={}), 'hl2')

    def test_ios_builds_each_selected_game(self):
        self.install_hl2()
        result = self.detect('--ios')
        self.assert_builds(result, 'hl2')
        self.assertIn('iPhone apps: hl2', result.stdout)
        self.install_portal2()
        for args, line in ((('--ios',), 'portal2 hl2'), (('--ios', '--game', 'hl2'), 'hl2'),
                           (('--ios', '--game', 'portal2'), 'portal2')):
            result = self.detect(*args)
            self.assert_builds(result, line)
            self.assertIn(f'iPhone apps: {line}', result.stdout)
        self.install_portal1()
        for args, line in ((('--ios',), 'portal2 hl2 portal1'), (('--ios', '--game', 'portal1'), 'portal1')):
            result = self.detect(*args)
            self.assert_builds(result, line)
            self.assertIn(f'iPhone apps: {line}', result.stdout)
        self.assertNotIn('iPhone', self.detect().stdout)


class SetupConfigTests(unittest.TestCase):
    """The config/local.json writer of setup.sh (its Python heredoc), run alone."""

    def write_config(self, config, team, *game_args):
        text = (ROOT / 'setup.sh').read_text()
        script = re.search(r'^python3 - "\$REPO/tools" "\$CONFIG".*?<<\'EOF\'\n(.*?)^EOF$', text, re.M | re.S).group(1)
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'local.json'
            if config is not None:
                path.write_text(json.dumps(config))
            result = subprocess.run([sys.executable, '-', str(ROOT / 'tools'), str(path), team, '', '', '0', '',
                                     *game_args], input=script, capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            return json.loads(path.read_text())

    def test_each_game_gets_its_own_ios_bundle_id(self):
        both = ('portal2', '/p2', '/p2l', '/p2.dylib', 'hl2', '/hl2', '/hl2l', '/hl2.dylib')
        config = self.write_config(None, 'ABCDE12345', *both)
        self.assertEqual(config['ios_bundle_id'], 'local.portal2recomp.abcde12345')
        self.assertEqual(config['games']['hl2']['ios_bundle_id'], 'local.hl2recomp.abcde12345')
        # An identifier already set is kept, and HL2 alone does not touch Portal 2's.
        config = self.write_config({'ios_bundle_id': 'my.portal2', 'games': {'hl2': {'ios_bundle_id': 'my.hl2'}}},
                                   'ABCDE12345', *both)
        self.assertEqual((config['ios_bundle_id'], config['games']['hl2']['ios_bundle_id']), ('my.portal2', 'my.hl2'))
        config = self.write_config({}, 'ABCDE12345', *both[4:])
        self.assertNotIn('ios_bundle_id', config)
        self.assertEqual(config['games']['hl2']['ios_bundle_id'], 'local.hl2recomp.abcde12345')
        # Without --ios (no team), no identifier is written.
        config = self.write_config(None, '', *both)
        self.assertNotIn('ios_bundle_id', config)
        self.assertNotIn('ios_bundle_id', config['games']['hl2'])


    def test_mel_keeps_its_real_folder_beside_its_links(self):
        mel = ('mel', '/mel', '/mell', '/mel.dylib')
        with mock.patch.dict(os.environ, {'P2_SETUP_MEL_LINKS': '/links'}):
            config = self.write_config(None, '', *mel)
        self.assertEqual((config['games']['mel']['game_root'], config['games']['mel']['game_links']), ('/mel', '/links'))
        # Complete Mel folder later on: no links any more.
        with mock.patch.dict(os.environ, {'P2_SETUP_MEL_LINKS': ''}):
            config = self.write_config(config, '', *mel)
        self.assertNotIn('game_links', config['games']['mel'])


class SetupDeviceTests(unittest.TestCase):
    """The iPhone choice of setup.sh --ios, run alone with a fake xcrun."""

    def pick(self, p2_device=None):
        text = (ROOT / 'setup.sh').read_text()
        block = re.search(r'^    DEVICE=.*?\}\'\)$', text, re.M | re.S).group(0)
        with tempfile.TemporaryDirectory() as tmp:
            xcrun = Path(tmp) / 'xcrun'
            xcrun.write_text('#!/bin/sh\n'
                             'echo "Larus  a.coredevice.local  00008130-000C25812613803A  available (paired)  iPhone 15 Pro Max (physical)"\n'
                             'echo "Other  b.coredevice.local  00008110-00112233445566AA  available (paired)  iPhone 13 (physical)"\n')
            xcrun.chmod(0o755)
            env = {k: v for k, v in os.environ.items() if not k.startswith('P2_')}
            env['PATH'] = f"{tmp}:{env['PATH']}"
            if p2_device:
                env['P2_DEVICE'] = p2_device
            result = subprocess.run(['bash', '-c', block + '\necho "$DEVICE"'], capture_output=True, text=True, env=env)
            self.assertEqual(result.returncode, 0, result.stderr)
            return result.stdout.strip()

    def test_first_iphone_by_default(self):
        self.assertEqual(self.pick(), '00008130-000C25812613803A')

    def test_p2_device_picks_the_iphone(self):
        self.assertEqual(self.pick('00008110-00112233445566AA'), '00008110-00112233445566AA')


class SetupTableTests(unittest.TestCase):
    def test_game_table_matches_profiles(self):
        # setup.sh names the app, log and Steam ids itself; tools/games.py must agree.
        text = (ROOT / 'setup.sh').read_text()
        for name, profile in games.GAMES.items():
            block = re.search(rf'^ *{name}\)\n(.*?);;', text, re.M | re.S).group(1)
            title = re.search(r'TITLE="([^"]+)"', block).group(1)
            self.assertEqual(f'{title} Natif', profile['app_name'])
            self.assertEqual(title.replace(' ', '').replace('-', '') + 'Natif.log', profile['log_name'])
            self.assertEqual(int(re.search(r'APPID=(\d+)', block).group(1)), profile['steam_appid'])
            self.assertEqual(int(re.search(r'LINUX_DEPOT=(\d+)', block).group(1)), profile['depot_id'])


if __name__ == '__main__':
    unittest.main()
