import contextlib
import copy
import io
import json
import os
import re
from pathlib import Path
import subprocess
import sys
import tempfile
import time
import unittest
from unittest.mock import patch
import zipfile

import editor_watch
import extension_release as release
import extension_suite as suite


def engine_install(root: Path) -> Path:
    """A fake UE 5.8 install: only the Build.version that extension_suite.engine_version reads."""
    (root / 'Engine/Build').mkdir(parents=True)
    (root / 'Engine/Build/Build.version').write_text(json.dumps({'MajorVersion': 5, 'MinorVersion': 8}))
    return root


class MonorepoTests(unittest.TestCase):
    def test_bad_uploaded_archive_never_promotes_index_and_draft_retry_recovers(self):
        class FakeGitHub:
            def __init__(self):
                self.index = release.read(release.ROOT / 'extensions-index.json')
                self.releases = {}
                self.index_writes = 0
                self.corrupt_download = True

            def __call__(self, *args):
                if args[0] == 'api':
                    return 'sha' if 'commits/HEAD' in args[1] else json.dumps(list(self.releases.values()))
                verb, tag = args[1:3]
                if verb == 'create':
                    self.releases[tag] = {'tag_name': tag, 'draft': True, 'bytes': Path(args[-1]).read_bytes().hex()}
                elif verb == 'download':
                    output = Path(args[args.index('--dir') + 1])
                    name = args[args.index('--pattern') + 1]
                    if tag == release.INDEX_TAG:
                        release.write(output / name, self.index)
                    else:
                        data = b'corrupted' if self.corrupt_download else bytes.fromhex(self.releases[tag]['bytes'])
                        (output / name).write_bytes(data)
                elif verb == 'edit':
                    self.releases[tag]['draft'] = False
                elif verb == 'upload':
                    if tag == release.INDEX_TAG:
                        self.index = release.read(Path(args[3]))
                        self.index_writes += 1
                    else:
                        self.releases[tag]['bytes'] = Path(args[3]).read_bytes().hex()
                else:
                    raise AssertionError(args)
                return ''

        github = FakeGitHub()
        original = copy.deepcopy(github.index)
        version = release.validate('UnrealAINiagara')['version']
        tag = f'niagara-v{version}'
        with tempfile.TemporaryDirectory() as temporary:
            archive = release.package('UnrealAINiagara', Path(temporary))
            with patch.object(release, 'gh', github), patch.object(release.subprocess, 'check_output', return_value='sha\n'):
                with self.assertRaisesRegex(ValueError, 'Uploaded archive differs'):
                    release.publish('UnrealAINiagara', archive)
                self.assertEqual(github.index_writes, 0)
                self.assertEqual(github.index, original)
                self.assertTrue(github.releases[tag]['draft'])
                github.corrupt_download = False
                release.publish('UnrealAINiagara', archive)
                self.assertEqual(github.index_writes, 1)
                self.assertFalse(github.releases[tag]['draft'])
                entry = next(e for e in github.index['extensions'] if e['pluginName'] == 'UnrealAINiagara')
                self.assertEqual(entry['releases'][version]['tag'], tag)
                # A full retry retains the initial workflow's bootstrap input.
                # The now-live index must be downloaded, preserving all history.
                with patch.object(release.subprocess, 'run') as probe:
                    probe.return_value.returncode = 0
                    release.publish('UnrealAINiagara', archive, bootstrap=True)
                self.assertEqual(github.index_writes, 2)
                self.assertIn('0.1.0', next(e for e in github.index['extensions']
                                          if e['pluginName'] == 'UnrealAINiagara')['releases'])
                with patch.object(release.subprocess, 'run') as probe:
                    probe.return_value.returncode = 1
                    probe.return_value.stderr = b'HTTP 503: temporarily unavailable'
                    with self.assertRaisesRegex(ValueError, 'Cannot determine'):
                        release.publish('UnrealAINiagara', archive, bootstrap=True)
                self.assertEqual(github.index_writes, 2)

    def test_misnested_new_extension_cannot_silently_escape_discovery(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            (root / 'extensions/UnrealAINew').mkdir(parents=True)
            release.write(root / 'extensions/UnrealAINew/extension.json', {'pluginName': 'UnrealAINew'})
            with patch.object(release, 'ROOT', root), self.assertRaisesRegex(ValueError, 'no matching top-level plugin'):
                release.components()

    def test_default_output_is_absolute(self):
        self.assertTrue(suite.default_output().is_absolute())

    def test_smoke_host_syncs_the_template_and_leaves_unchanged_files_alone(self):
        with tempfile.TemporaryDirectory() as temporary:
            out = Path(temporary)
            engine = engine_install(out / 'UE_5.8')
            with patch.object(suite, 'default_output', return_value=out):
                project = suite.smoke_host(engine)
                self.assertEqual(project, out / 'smoke-host' / suite.engine_key(engine) / 'UnrealTestProject/UnrealTestProject.uproject')
                template = suite.ROOT / 'tests/smoke-host'
                expected = {f.relative_to(template) for f in template.rglob('*') if f.is_file()}
                host_files = {f.relative_to(project.parent) for f in project.parent.rglob('*') if f.is_file()}
                self.assertEqual({f for f in host_files if f.parts[0] != 'Plugins'}, expected)
                self.assertIn(Path('Plugins/UnrealMCP/UnrealMCP.uplugin'), host_files)
                self.assertFalse(any(p in suite.EXCLUDED for f in host_files for p in f.parts), 'no build outputs are copied')
                target = project.parent / 'Source/UnrealTestProjectEditor.Target.cs'
                stamp = target.stat().st_mtime_ns
                (project.parent / 'Config/DefaultGame.ini').write_text('drift')
                suite.smoke_host(engine)
                self.assertEqual(target.stat().st_mtime_ns, stamp, 'an unchanged Target.cs must not be rewritten')
                self.assertEqual((project.parent / 'Config/DefaultGame.ini').read_bytes(), (template / 'Config/DefaultGame.ini').read_bytes())

    def test_smoke_host_is_per_engine_install(self):
        """Two installs of one UE version never share a smoke host's Intermediate (mixed headers, C2011)."""
        with tempfile.TemporaryDirectory() as temporary:
            out = Path(temporary)
            first, second = engine_install(out / 'C/UE_5.8'), engine_install(out / 'D/UE_5.8')
            with patch.object(suite, 'default_output', return_value=out):
                self.assertNotEqual(suite.smoke_host(first).parent, suite.smoke_host(second).parent)
                self.assertEqual(suite.smoke_host(first), suite.smoke_host(first))

    def test_local_ue_lock_excludes_a_second_holder_and_releases(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / 'ue.lock'
            with suite.machine_lock(path=path):
                with self.assertRaises(OSError):
                    with suite.machine_lock(path=path, timeout_seconds=0):
                        self.fail('A second holder acquired the lock')
            with suite.machine_lock(path=path, timeout_seconds=0):
                pass

    def test_package_is_deterministic_source_only_and_contains_one_plugin(self):
        with tempfile.TemporaryDirectory() as temporary:
            output = Path(temporary)
            package = release.package('UnrealAINiagara', output)
            first = package.read_bytes()
            self.assertEqual(first, release.package('UnrealAINiagara', output).read_bytes())
            with zipfile.ZipFile(package) as archive:
                names = archive.namelist()
                self.assertTrue(any(n.endswith('UnrealAINiagara.uplugin') for n in names))
                self.assertEqual(archive.read('UnrealAINiagara/README.md'),
                                 (release.ROOT / 'extensions/UnrealAINiagara/README.md').read_bytes())
                self.assertTrue(any(n.endswith('UnrealAINiagaraSpec.cpp') for n in names))
                self.assertTrue(all(n.startswith('UnrealAINiagara/') for n in names))
                self.assertFalse(any('/Binaries/' in n or '/Intermediate/' in n for n in names))

    def test_independent_publication_preserves_other_packages_and_history(self):
        index = release.read(release.ROOT / 'extensions-index.json')
        before = copy.deepcopy(index)
        metadata = release.validate('UnrealAINiagara')
        metadata['version'] = '0.2.0'
        result = release.update_index(index, metadata, 'niagara-v0.2.0', 'a' * 64)
        self.assertEqual(index, before)
        old = {e['pluginName']: e for e in before['extensions']}
        new = {e['pluginName']: e for e in result['extensions']}
        for plugin in old:
            if plugin != 'UnrealAINiagara':
                self.assertEqual(old[plugin], new[plugin])
        self.assertEqual(new['UnrealAINiagara']['version'], '0.2.0')
        self.assertIn('0.1.0', new['UnrealAINiagara']['releases'])
        self.assertEqual(new['UnrealAINiagara']['releases']['0.2.0']['tag'], 'niagara-v0.2.0')

    def test_published_versions_cannot_be_overwritten(self):
        index = release.read(release.ROOT / 'extensions-index.json')
        meta = release.validate('UnrealAINiagara')
        tag = f"niagara-v{meta['version']}"
        index = release.update_index(index, meta, tag, 'a' * 64)
        self.assertEqual(index, release.update_index(index, meta, tag, 'a' * 64))
        with self.assertRaisesRegex(ValueError, 'immutable'):
            release.update_index(index, meta, tag, 'b' * 64)

    def test_isolated_profiles_have_no_sibling_files_and_preserve_spec_sources(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            engine = root / 'engine'
            suite.write_json(engine / 'Engine/Build/Build.version', {'MajorVersion': 5, 'MinorVersion': 8})
            project = suite.prepare(engine, 'isolated/Niagara', ['UnrealAINiagara'], root / 'out', strict=True)
            plugins = project.parent / 'Plugins'
            self.assertEqual({p.name for p in plugins.iterdir()}, {'UnrealMCP', 'UnrealAINiagara'})
            self.assertTrue(list((plugins / 'UnrealAINiagara').rglob('*Spec.cpp')))
            rules = next((plugins / 'UnrealAINiagara').rglob('*.Build.cs')).read_text()
            self.assertIn('bUseUnity = false', rules)
            self.assertIn('PCHUsageMode.NoPCHs', rules)
            self.assertNotIn('UnrealMcpEditorTests', (plugins / 'UnrealMCP/UnrealMCP.uplugin').read_text())
            # Plant an unexpected plugin: a reused dirty profile must fail closed.
            (plugins / 'UnrealAIPCG').mkdir()
            with self.assertRaisesRegex(ValueError, 'Unexpected plugin'):
                suite.prepare(engine, 'isolated/Niagara', ['UnrealAINiagara'], root / 'out', strict=True)

    def test_isolated_core_builds_the_test_module_strict_and_the_core_as_usual(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            engine = root / 'engine'
            suite.write_json(engine / 'Engine/Build/Build.version', {'MajorVersion': 5, 'MinorVersion': 8})
            argv = ['extension_suite.py', '--engine', str(engine), '--output', str(root / 'out'), '--mode', 'isolated',
                    '--extensions', 'UnrealAINiagara']
            built = []
            with patch.object(suite, 'machine_lock'), patch.object(suite, 'build', lambda engine, project: built.append(project)), \
                    patch.object(suite.sys, 'argv', argv):
                self.assertEqual(suite.main(), 0)
            core, niagara = (project.parent / 'Plugins/UnrealMCP' for project in built)
            source = core / 'Source'
            self.assertIn(suite.TEST_MODULE, (core / 'UnrealMCP.uplugin').read_text())
            tests = (source / suite.TEST_MODULE / f'{suite.TEST_MODULE}.Build.cs').read_text()
            self.assertIn('PCHUsage = PCHUsageMode.NoPCHs;', tests)
            self.assertIn('bUseUnity = false;', tests)
            # The core's own modules build strict in BuildPlugin; here they keep their committed rules.
            editor = 'UnrealMcpEditor/UnrealMcpEditor.Build.cs'
            self.assertEqual((source / editor).read_text(), (suite.ROOT / 'UnrealMCP/Source' / editor).read_text())
            self.assertNotIn(suite.TEST_MODULE, (niagara / 'UnrealMCP.uplugin').read_text())

    def test_a_module_the_strict_rewrite_cannot_reach_fails_loud(self):
        rules = Path('X.Build.cs')
        for text in ('bUseUnity = true;', 'PCHUsage = A; PCHUsage = B;'):
            with self.assertRaisesRegex(ValueError, 'PCHUsage'):
                suite.strict_rules(text, rules)
        strict = suite.strict_rules('\t\tPCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;\n\t\tbUseUnity = true;\n', rules)
        self.assertEqual(re.findall(r'bUseUnity\s*=\s*\w+', strict), ['bUseUnity = false'])

    def test_unchanged_profile_does_not_invalidate_ubt_caches(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            engine = root / 'engine'
            suite.write_json(engine / 'Engine/Build/Build.version', {'MajorVersion': 5, 'MinorVersion': 8})
            project = suite.prepare(engine, 'all', ['UnrealAINiagara'], root / 'out', core_tests=True)
            files = [p for p in project.parent.rglob('*') if p.is_file()]
            stamps = {p: p.stat().st_mtime_ns for p in files}
            suite.prepare(engine, 'all', ['UnrealAINiagara'], root / 'out', core_tests=True)
            self.assertEqual(stamps, {p: p.stat().st_mtime_ns for p in files})
            descriptor = suite.extensions()['UnrealAINiagara'] / 'UnrealAINiagara.uplugin'
            copied = project.parent / 'Plugins/UnrealAINiagara/UnrealAINiagara.uplugin'
            self.assertEqual(descriptor.read_bytes(), copied.read_bytes())

    def test_report_gate_catches_missing_extension_and_missing_individual_test(self):
        with tempfile.TemporaryDirectory() as temporary:
            report = Path(temporary) / 'index.json'
            minimum = release.read(release.ROOT / 'tests/automation-inventory.json')['UnrealAINiagara']
            tests = [{'fullTestPath': f'UnrealAINiagara.case{i}', 'state': 'Success'} for i in range(minimum)]
            suite.write_json(report, {'failed': 0, 'tests': tests})
            self.assertEqual(suite.check_report(report, ['UnrealAINiagara'], core_tests=False)['passed'], minimum)
            suite.write_json(report, {'failed': 0, 'tests': tests[:-1]})
            with self.assertRaisesRegex(ValueError, 'Missing Automation coverage'):
                suite.check_report(report, ['UnrealAINiagara'], core_tests=False)
            suite.write_json(report, {'failed': 0, 'tests': tests})
            with self.assertRaisesRegex(ValueError, 'Missing Automation coverage'):
                suite.check_report(report, ['UnrealAINiagara', 'UnrealAIPCG'], core_tests=False)

    def test_report_gate_requires_only_the_selected_plugins_not_ones_sharing_their_prefix(self):
        with tempfile.TemporaryDirectory() as temporary:
            report = Path(temporary) / 'index.json'
            inventory = release.read(release.ROOT / 'tests/automation-inventory.json')
            terrain = {k: v for k, v in inventory.items() if k == 'UnrealAIMeshTerrain' or k.startswith('UnrealAIMeshTerrain.')}
            tests = [{'fullTestPath': f'{prefix}.case{i}', 'state': 'Success'} for prefix, count in terrain.items() for i in range(count)]
            suite.write_json(report, {'failed': 0, 'tests': tests})
            # UnrealAIMeshTerrainWater (inventory too) is not selected: its tests are not required.
            self.assertIn('UnrealAIMeshTerrainWater', inventory)
            self.assertEqual(suite.check_report(report, ['UnrealAIMeshTerrain'], core_tests=False)['prefixes'], len(terrain))

    def test_missing_report_and_nonpassing_tests_are_failures(self):
        with tempfile.TemporaryDirectory() as temporary:
            report = Path(temporary) / 'index.json'
            with self.assertRaises(FileNotFoundError):
                suite.check_report(report, [])
            suite.write_json(report, {'failed': 0, 'tests': [{'fullTestPath': 'UnrealAINiagara.case', 'state': 'NotRun'}]})
            with self.assertRaisesRegex(ValueError, 'did not pass'):
                suite.check_report(report, ['UnrealAINiagara'], core_tests=False)

    def test_every_extension_has_inventory_and_unique_tools(self):
        inventory = release.read(release.ROOT / 'tests/automation-inventory.json')
        ids, tools = set(), set()
        for plugin in release.components():
            metadata = release.validate(plugin)
            self.assertIn(plugin, inventory)
            self.assertNotIn(metadata['extensionId'], ids)
            ids.add(metadata['extensionId'])
            for tool in metadata['tools']:
                self.assertNotIn(tool['name'], tools)
                tools.add(tool['name'])

    def test_index_records_carry_the_engine_gate_and_experimental_flag_per_release(self):
        index = release.read(release.ROOT / 'extensions-index.json')
        terrain = release.validate('UnrealAIMeshTerrain')
        niagara = release.validate('UnrealAINiagara')
        index = release.update_index(index, terrain, f"mesh-terrain-v{terrain['version']}", 'a' * 64)
        index = release.update_index(index, niagara, f"niagara-v{niagara['version']}", 'b' * 64)
        entries = {e['pluginName']: e for e in index['extensions']}
        self.assertEqual(entries['UnrealAIMeshTerrain']['minEngineVersion'], '5.8')
        self.assertIs(entries['UnrealAIMeshTerrain']['experimental'], True)
        record = entries['UnrealAIMeshTerrain']['releases'][terrain['version']]
        self.assertEqual((record['minEngineVersion'], record['experimental']), ('5.8', True))
        record = entries['UnrealAINiagara']['releases'][niagara['version']]
        self.assertEqual(record['minEngineVersion'], '5.7')
        self.assertNotIn('experimental', record)  # only a set flag is written

        # A later version without the flag drops it from the entry; the history keeps what each version declared.
        stable = {**terrain, 'version': '0.2.0'}
        del stable['experimental']
        index = release.update_index(index, stable, 'mesh-terrain-v0.2.0', 'c' * 64)
        entry = next(e for e in index['extensions'] if e['pluginName'] == 'UnrealAIMeshTerrain')
        self.assertNotIn('experimental', entry)
        self.assertNotIn('experimental', entry['releases']['0.2.0'])
        self.assertIs(entry['releases'][terrain['version']]['experimental'], True)

    def test_a_release_published_before_the_gates_gains_them_but_stays_immutable(self):
        index = release.read(release.ROOT / 'extensions-index.json')
        meta = release.validate('UnrealAINiagara')
        tag = f"niagara-v{meta['version']}"
        index = release.update_index(index, meta, tag, 'a' * 64)
        entry = next(e for e in index['extensions'] if e['pluginName'] == 'UnrealAINiagara')
        legacy = entry['releases'][meta['version']]
        del legacy['minEngineVersion']  # as published by the tooling before minEngineVersion existed
        republished = release.update_index(index, meta, tag, 'a' * 64)
        entry = next(e for e in republished['extensions'] if e['pluginName'] == 'UnrealAINiagara')
        self.assertEqual(entry['releases'][meta['version']]['minEngineVersion'], '5.7')
        with self.assertRaisesRegex(ValueError, 'immutable'):
            release.update_index(index, meta, tag, 'b' * 64)
        with self.assertRaisesRegex(ValueError, 'immutable'):
            release.update_index(republished, {**meta, 'minEngineVersion': '5.8'}, tag, 'a' * 64)
        # A record storing a gate unset (null / false) is the same as one without it.
        legacy.update(minEngineVersion=None, experimental=False)
        republished = release.update_index(index, meta, tag, 'a' * 64)
        record = next(e for e in republished['extensions'] if e['pluginName'] == 'UnrealAINiagara')['releases'][meta['version']]
        self.assertEqual(record['minEngineVersion'], '5.7')
        self.assertNotIn('experimental', record)
        # Dropping a gate from an already gated version is a change.
        with self.assertRaisesRegex(ValueError, 'immutable'):
            release.update_index(republished, {k: v for k, v in meta.items() if k != 'minEngineVersion'}, tag, 'a' * 64)

    def test_experimental_must_match_the_uplugin(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            folder = root / 'extensions/UnrealAINew'
            (folder / 'Source').mkdir(parents=True)
            (folder / 'Tests/e2e/tools').mkdir(parents=True)
            (folder / 'Tests/e2e/tools/a.e2e.json').write_text('{}')
            (folder / 'Source/A.cpp').write_text('UnrealMcpRql::PluginVersion(TEXT("UnrealAINew"))')
            metadata = {'pluginName': 'UnrealAINew', 'version': '0.1.0'}
            with patch.object(release, 'ROOT', root):
                for experimental_uplugin, experimental_metadata, ok in (
                        (False, None, True), (True, True, True), (True, None, False), (False, True, False), (True, 'yes', False)):
                    release.write(folder / 'UnrealAINew.uplugin', {'VersionName': '0.1.0', 'IsExperimentalVersion': experimental_uplugin})
                    extra = {} if experimental_metadata is None else {'experimental': experimental_metadata}
                    release.write(folder / 'extension.json', {**metadata, **extra})
                    if ok:
                        release.validate('UnrealAINew')
                    else:
                        with self.assertRaisesRegex(ValueError, 'experimental'):
                            release.validate('UnrealAINew')

    def test_migrated_catalog_names_remain_valid_cli_install_aliases(self):
        seed = release.read(release.ROOT / 'extensions-index.json')
        for entry in seed['extensions']:
            metadata = release.validate(entry['pluginName'])
            self.assertEqual(metadata['extensionId'], entry['extensionId'])
            self.assertEqual(metadata['name'], entry['name'])

    def test_agents_are_told_about_every_extension_with_its_identity(self):
        # The editor's bundled list of extensions agents can install (offline too) names each one as its extension.json.
        source = (release.ROOT / 'UnrealMCP/Source/UnrealMcpRql/Private/UnrealMcpAvailableExtensions.cpp').read_text(encoding='utf-8')
        for plugin in release.components():
            metadata = release.validate(plugin)
            self.assertIn(f'{{ TEXT("{metadata["extensionId"]}"), TEXT("{metadata["name"]}"), TEXT("{plugin}"),', source)

    def test_min_engine_version_is_validated_and_compared_by_major_minor(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            folder = root / 'extensions/UnrealAINew'
            folder.mkdir(parents=True)
            (folder / 'UnrealAINew.uplugin').write_text('{}')
            with patch.object(release, 'ROOT', root):
                release.write(folder / 'extension.json', {'pluginName': 'UnrealAINew'})
                self.assertIsNone(release.min_engine('UnrealAINew'))
                self.assertTrue(release.supports_engine('UnrealAINew', (5, 5)))
                release.write(folder / 'extension.json', {'pluginName': 'UnrealAINew', 'minEngineVersion': '5.8'})
                self.assertEqual(release.min_engine('UnrealAINew'), (5, 8))
                self.assertFalse(release.supports_engine('UnrealAINew', (5, 7)))
                self.assertTrue(release.supports_engine('UnrealAINew', (5, 8)))
                self.assertTrue(release.supports_engine('UnrealAINew', (5, 10)))
                self.assertTrue(release.supports_engine('UnrealAINew', (6, 0)))
                for bad in ('5.8.0', '5', 'five', 58, '05.8'):
                    release.write(folder / 'extension.json', {'pluginName': 'UnrealAINew', 'minEngineVersion': bad})
                    with self.assertRaisesRegex(ValueError, 'minEngineVersion'):
                        release.min_engine('UnrealAINew')

    def test_every_extension_declares_the_engines_it_builds_on(self):
        # The data that replaced the CI's hard-coded "extensions need UE 5.7+": no extension on UE 5.5 / 5.6, Mesh Terrain
        # (MeshPartition) and its water (MeshPartitionWater) only from UE 5.8.
        for plugin in release.components():
            self.assertIsNotNone(release.min_engine(plugin), plugin)
            self.assertFalse(release.supports_engine(plugin, (5, 6)), plugin)
        ue58 = {'UnrealAIMeshTerrain', 'UnrealAIMeshTerrainWater'}
        for plugin in ue58:
            self.assertEqual(release.min_engine(plugin), (5, 8))
            self.assertNotIn(plugin, suite.for_engine((5, 7), None))
            self.assertIn(plugin, suite.for_engine((5, 8), None))
        self.assertEqual(suite.for_engine((5, 6), None), [])
        self.assertEqual(sorted(suite.for_engine((5, 7), None)), sorted(set(release.components()) - ue58))
        self.assertEqual(suite.for_engine((5, 7), ['UnrealAIMeshTerrain', 'UnrealAIPCG']), ['UnrealAIPCG'])

    def test_suite_on_an_older_engine_neither_prepares_nor_builds_a_newer_extension(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            engine = root / 'engine'
            suite.write_json(engine / 'Engine/Build/Build.version', {'MajorVersion': 5, 'MinorVersion': 7})
            built, ran = [], []
            argv = ['extension_suite.py', '--engine', str(engine), '--output', str(root / 'out'), '--mode', 'automation']
            with patch.object(suite, 'machine_lock'), patch.object(suite, 'build', lambda engine, project: built.append(project)),                     patch.object(suite, 'automation', lambda engine, project, selected, *a, **k: ran.append(selected) or {}),                     patch.object(suite.sys, 'argv', argv):
                self.assertEqual(suite.main(), 0)
                argv[-1:] = ['automation', '--extensions', 'UnrealAIMeshTerrain']
                self.assertEqual(suite.main(), 0)
            self.assertEqual(len(built), 2)
            self.assertNotIn('UnrealAIMeshTerrain', ran[0])
            self.assertEqual(ran[1], [])
            for project in built:
                self.assertFalse((project.parent / 'Plugins/UnrealAIMeshTerrain').exists())
                self.assertNotIn('UnrealAIMeshTerrain', project.read_text())
            self.assertTrue(built[0].parent.name.startswith('all-'), 'every extension this engine builds is an "all" profile')
            self.assertNotEqual(built[0].parent.name, built[1].parent.name, 'profiles of different plugin sets never share a folder')

    def test_full_mode_keeps_a_given_bridge_and_fetches_only_the_missing_server(self):
        import suite_dependencies
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            engine = root / 'engine'
            suite.write_json(engine / 'Engine/Build/Build.version', {'MajorVersion': 5, 'MinorVersion': 8})
            bridge = root / 'my-bridge'
            bridge.write_text('built from this commit')
            fetched, ran = [], []
            published = root / 'published-server'

            def published_server(smoke, folder):
                fetched.append('server')
                return published

            def published_bridge(*a):
                fetched.append('bridge')
                return root / 'published-bridge'

            argv = ['extension_suite.py', '--engine', str(engine), '--output', str(root / 'out'), '--mode', 'full',
                    '--extensions', 'UnrealAILandscape', '--bridge', str(bridge)]
            with patch.object(suite, 'machine_lock'), patch.object(suite, 'build', lambda engine, project: None), \
                    patch.object(suite, 'automation', lambda engine, project, selected, timeout, server, bridge_path, *a, zen_dir: ran.append((server, bridge_path, zen_dir)) or {}), \
                    patch.object(suite_dependencies, 'published_server', published_server), \
                    patch.object(suite_dependencies, 'published_bridge', published_bridge), \
                    patch.object(suite.sys, 'argv', argv):
                self.assertEqual(suite.main(), 0)
            self.assertEqual(fetched, ['server'], 'only the missing server is fetched')
            # DEV-296: the editor's private Zen store lives in the output root (scripts/ue_zen.py).
            self.assertEqual(ran, [(published, bridge.resolve(), (root / 'out').resolve() / 'zen')], 'the given bridge reaches the live E2E')

            missing = argv[:-1] + [str(root / 'nope')]
            with patch.object(suite, 'machine_lock'), patch.object(suite.sys, 'argv', missing):
                with self.assertRaisesRegex(ValueError, '--bridge .* is not a file'):
                    suite.main()

    def test_bridge_without_server_outside_full_mode_is_an_error_not_ignored(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            engine = root / 'engine'
            suite.write_json(engine / 'Engine/Build/Build.version', {'MajorVersion': 5, 'MinorVersion': 8})
            argv = ['extension_suite.py', '--engine', str(engine), '--output', str(root / 'out'), '--mode', 'automation',
                    '--bridge', str(root / 'b')]
            with patch.object(suite, 'machine_lock'), patch.object(suite.sys, 'argv', argv), \
                    patch('sys.stderr'), self.assertRaises(SystemExit):
                suite.main()
            # A server without a bridge fails before the build, not in automation() after it.
            argv[-2:] = ['--server', str(root / 's')]
            with patch.object(suite, 'machine_lock'), patch.object(suite, 'build', lambda *a: self.fail('built before the argument error')), \
                    patch.object(suite.sys, 'argv', argv), patch('sys.stderr'), self.assertRaises(SystemExit):
                suite.main()


class EditorFailureTests(unittest.TestCase):
    """automation() with a Python script in place of the editor: what a run without a report leaves in the job log."""

    def run_editor(self, body: str, timeout: int = 60) -> tuple[str, str]:
        popen = suite.subprocess.Popen
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            fake = root / 'editor.py'
            fake.write_text('import os, sys, time\n'
                            'log = next(a.split("=", 1)[1] for a in sys.argv if a.startswith("-abslog="))\n' + body, encoding='utf-8')
            out = io.StringIO()

            def start(command, *args, **options):  # the patch is global: a Windows taskkill must stay itself
                if str(command[0]) == str(root / suite.UE_EDITOR):
                    command = [sys.executable, str(fake), *command[1:]]
                return popen(command, *args, **options)

            with patch.object(suite.subprocess, 'Popen', start), patch.object(editor_watch, 'CRASH_GRACE', 2), \
                    patch.object(editor_watch, 'sample_stacks'), \
                    contextlib.redirect_stdout(out), self.assertRaises(suite.EditorFailure) as raised:
                suite.automation(root, root / 'Host.uproject', [], timeout, zen_dir=root / 'zen')
            return str(raised.exception), out.getvalue()

    def test_an_exit_without_a_report_names_the_code_and_prints_the_log_tail(self):
        error, out = self.run_editor('open(log, "w").write("".join(f"::error::##[error]line {i}\\n" for i in range(150)))\nsys.exit(3)\n')
        self.assertIn('Editor exited with code 3 (0x3) without Automation report', error)
        self.assertIn('exited with code 3 (0x3); last 100 lines of', out)
        printed = [line for line in out.splitlines() if 'line ' in line]
        self.assertEqual(printed, [f'editor.log| ::error::## [error]line {i}' for i in range(50, 150)])

    @unittest.skipIf(os.name == 'nt', 'POSIX signals')
    def test_a_crash_signal_is_named_and_a_missing_log_does_not_hide_the_failure(self):
        error, out = self.run_editor('os.kill(os.getpid(), 9)\n')
        self.assertIn('Editor exited with code -9 (Killed', error)
        self.assertIn('editor.log| (log not readable yet)', out)

    def test_a_timeout_is_not_reported_as_an_exit(self):
        error, out = self.run_editor('open(log, "w").write("Loading\\n")\ntime.sleep(60)\n', timeout=8)
        self.assertIn('Editor timed out after 8 s without Automation report', error)
        self.assertIn('still running; last 100 lines', out)
        self.assertIn('editor.log| Loading', out)

    CRASH = ('import pathlib\n'
             'report = pathlib.Path(log).parent\n'
             'open(log, "w").write("[2026.12.27-23.34.24:270][941]LogMac: === Critical error: ===\\nSIGABRT: abort() called\\n")\n')

    def test_a_crashed_editor_that_hangs_fails_soon_with_what_it_printed(self):
        started = time.monotonic()
        error, out = self.run_editor(self.CRASH + 'print("libc++abi: terminating", file=sys.stderr, flush=True)\ntime.sleep(300)\n', timeout=200)
        self.assertLess(time.monotonic() - started, 60)
        self.assertIn('Editor crashed (critical error in editor.log, still running', error)
        self.assertIn('without Automation report', error)
        self.assertIn('editor.stderr| libc++abi: terminating', out)

    def test_a_crashed_editor_that_exits_is_reported_by_its_code(self):
        error, _ = self.run_editor(self.CRASH + 'time.sleep(1)\nsys.exit(1)\n')
        self.assertIn('Editor exited with code 1', error)

    def test_a_crash_while_writing_the_report_does_not_wait_for_the_rest_of_it(self):
        started = time.monotonic()
        error, _ = self.run_editor(self.CRASH + '(report / "index.json").write_text("{")\ntime.sleep(300)\n', timeout=200)
        self.assertLess(time.monotonic() - started, 60)
        self.assertIn('without a readable Automation report', error)

    def test_a_crash_that_fails_the_last_e2e_check_is_reported_as_a_crash(self):
        popen, out = suite.subprocess.Popen, io.StringIO()
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            binary = root / 'binary'
            binary.touch()
            logs = []

            def start(command, *args, **options):
                if str(command[0]) == str(root / suite.UE_EDITOR):
                    options.pop('stdout').write(b'')
                    logs.append(Path(next(a.split('=', 1)[1] for a in command if a.startswith('-abslog='))))
                    (logs[0].parent / 'index.json').write_text('{}', encoding='utf-8')
                elif str(command[0]) != str(binary):
                    return popen(command, *args, **options)
                return popen([sys.executable, '-c', 'import time; time.sleep(60)'], start_new_session=suite.NEW_SESSION)

            def last_check_fails(*_, **__):
                logs[0].write_text('LogMac: === Critical error: ===\n', encoding='utf-8')
                return ['P/rql-query: connection lost']

            with patch.object(suite.subprocess, 'Popen', start), patch.object(editor_watch, 'CRASH_GRACE', 1), \
                    patch.object(editor_watch, 'sample_stacks') as sample, \
                    patch.object(suite, 'check_report', return_value={}), patch.object(suite.smoke, 'wait_port', return_value=True), \
                    patch.object(suite.smoke, 'mcp_initialize', return_value=(200, 's')), \
                    patch.object(suite.smoke, 'mcp_list_tools', return_value=[]), \
                    patch('run_extension_e2e.run', last_check_fails), \
                    contextlib.redirect_stdout(out), self.assertRaises(suite.EditorFailure) as raised:
                suite.automation(root, root / 'Host.uproject', [], 60, binary, binary, zen_dir=root / 'zen')
        self.assertIn('Editor crashed', str(raised.exception))
        self.assertIn('connection lost', str(raised.exception))
        sample.assert_called_once()


class CrashWatchTests(unittest.TestCase):
    def test_every_desktop_platforms_header_is_a_crash_and_mentions_of_it_are_not(self):
        header = '=== Critical error: ==='
        for line in (f'[2026.12.27-23.34.24:270][941]LogMac: {header}', f'[2026.12.27-23.34.24:270][  1]LogCore: {header}',
                     f'[2026.12.27-23.34.24:270][941]LogWindows: Error: {header}', f'LogHAL: {header}'):
            self.assertRegex('LogInit: up\n' + line + '\n', editor_watch.CRITICAL_ERROR)
        for line in (f'[2026.12.27-23.34.24:270][941]LogAutomationController: Display: Test Started. Name={{finds {header}}}',
                     f'[2026.12.27-23.34.24:270][941]LogTemp: LogMac: {header}', header,
                     '[2026.12.27-23.34.24:270][941]LogOutputDevice: Error: === Handled ensure: ==='):
            self.assertNotRegex(line + '\n', editor_watch.CRITICAL_ERROR)

    def test_a_line_written_in_two_pieces_is_found_and_the_grace_starts_then(self):
        with tempfile.TemporaryDirectory() as temporary, patch.object(editor_watch, 'sample_stacks') as sample, \
                contextlib.redirect_stdout(io.StringIO()):
            log = Path(temporary) / 'editor.log'
            watch = editor_watch.CrashWatch(1, log, Path(temporary) / 'stacks.txt')
            self.assertFalse(watch.crashed())  # no log yet
            with log.open('a', encoding='utf-8') as stream:
                for text in ('LogInit: up\nLogMac: === Crit', 'ical error: ===\n'):
                    sample.assert_not_called()
                    stream.write(text)
                    stream.flush()
                    self.assertFalse(watch.crashed())
            sample.assert_called_once()
            with patch.object(editor_watch, 'CRASH_GRACE', 0):
                self.assertTrue(watch.crashed())
            sample.assert_called_once()

    def test_a_failing_sample_does_not_fail_the_run(self):
        out = io.StringIO()
        with tempfile.TemporaryDirectory() as temporary, contextlib.redirect_stdout(out), \
                patch.object(editor_watch.sys, 'platform', 'darwin'):
            for error in (FileNotFoundError('sample'), subprocess.TimeoutExpired('sample', 30)):
                with patch.object(editor_watch.subprocess, 'run', side_effect=error):
                    editor_watch.sample_stacks(1, Path(temporary) / 'stacks.txt')
        self.assertEqual(out.getvalue().count('No stacks of editor PID 1'), 2)


class SlowStopTests(unittest.TestCase):
    """kill_owned() when the killed process does not end in time (a busy runner)."""

    def setUp(self):
        self.process = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(60)'], start_new_session=suite.NEW_SESSION)
        self.addCleanup(self.process.wait)
        self.addCleanup(suite.kill_owned, self.process)
        self.out = io.StringIO()

    def never_ends(self):
        return patch.object(self.process, 'wait', side_effect=subprocess.TimeoutExpired('editor', suite.STOP_SECONDS))

    def test_it_is_logged_and_does_not_raise(self):
        with self.never_ends() as wait, contextlib.redirect_stdout(self.out):
            suite.kill_owned(self.process)
        wait.assert_called_once_with(timeout=suite.STOP_SECONDS)
        self.assertIn(f'owned process {self.process.pid} is still running {suite.STOP_SECONDS} s after its kill', self.out.getvalue())

    def test_a_refused_kill_does_not_raise(self):
        # Windows refuses to kill a process that is already terminating, macOS a group whose leader only waits to be reaped.
        failed = subprocess.CompletedProcess([], 1, b'', b'')
        with self.never_ends(), contextlib.redirect_stdout(self.out), \
                patch.object(suite.subprocess, 'run', return_value=failed), \
                patch.object(self.process, 'kill', side_effect=PermissionError), \
                patch.object(suite.os, 'killpg', side_effect=PermissionError, create=True), \
                patch.object(suite.signal, 'SIGKILL', 9, create=True):
            for new_session in (True, False):
                with self.subTest(new_session=new_session), patch.object(suite, 'NEW_SESSION', new_session):
                    suite.kill_owned(self.process)
        self.assertEqual(self.out.getvalue().count('is still running'), 2)

    def test_a_good_report_still_passes(self):
        popen = subprocess.Popen
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)

            def start(command, *args, **options):  # the patch is global: a Windows taskkill must stay itself
                if str(command[0]) != str(root / suite.UE_EDITOR):
                    return popen(command, *args, **options)
                report = next(a.split('=', 1)[1] for a in command if a.startswith('-ReportExportPath='))
                (Path(report) / 'index.json').write_text('{}', encoding='utf-8')
                return self.process

            with self.never_ends(), contextlib.redirect_stdout(self.out), \
                    patch.object(suite, 'check_report', return_value={'passed': 1}), \
                    patch.object(suite.subprocess, 'Popen', start):
                result = suite.automation(root, root / 'Host.uproject', [], 60, zen_dir=root / 'zen')
        self.assertEqual(result['passed'], 1)
        self.assertIn('is still running', self.out.getvalue())


if __name__ == '__main__':
    unittest.main()
