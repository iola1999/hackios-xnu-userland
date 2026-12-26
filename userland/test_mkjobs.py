#!/usr/bin/env python3
"""Check that on-demand jobs retain separate filenames and Mach services."""
import os
from pathlib import Path
import plistlib
import subprocess
import sys
import tempfile
import unittest


class JobGenerationTest(unittest.TestCase):
    def test_system_keybag_services(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            daemons = root / 'System/Library/LaunchDaemons'
            daemons.mkdir(parents=True)
            binary = root / 'usr/libexec/keybagd'
            binary.parent.mkdir(parents=True)
            binary.touch()
            label = 'com.apple.mobile.keybagd'
            services = {label + '.mach': True, label + '.xpc': True}
            job = dict(Label=label, ProgramArguments=['/usr/libexec/keybagd', '-t', '15'],
                       MachServices=services, OnDemand=True, RunAtLoad=True)
            name = label + '.plist'
            (daemons / name).write_bytes(plistlib.dumps(job))
            dest = root / 'jobs'
            subprocess.run([sys.executable, str(Path(__file__).with_name('mkjobs.py')), '--rest',
                            str(root), str(dest)], check=True, env=dict(os.environ, ALLOW=''),
                           stdout=subprocess.DEVNULL)
            generated = plistlib.loads((dest / name).read_bytes())
            self.assertEqual(generated['MachServices'], services)
            self.assertEqual(generated['ProgramArguments'], job['ProgramArguments'])

    def test_wireless_accessory_jobs(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            daemons = root / 'System/Library/LaunchDaemons'
            daemons.mkdir(parents=True)
            binary = root / 'usr/libexec/worker'
            binary.parent.mkdir(parents=True)
            binary.touch()
            out = root / 'jobs'
            bt = 'com.apple.bluetooth.connections'
            notify = 'com.apple.notifyd.matching'
            match = 'com.apple.accessoryd.btServiceMatching'
            attached = {'com.apple.carkit.carplay-attached': {'Notification': 'attached'}}
            car = {'CarPlay': {'serviceUUIDs': ['test-service']}}
            transport = {match: {'service': {'IOMatchLaunchStream': True}}}
            expected = {'accessoryd': transport, 'caraccessoryd': {notify: attached},
                        'carkitd': {bt: car, notify: attached}, 'other': {}}
            events = {**transport, bt: dict(car, Other={}), notify: dict(attached, Other={}),
                      'com.apple.iokit.matching': {'usbHost': {}}}
            for name in [*expected, 'dockaccessoryd']:
                label = 'com.apple.' + name
                job = dict(Label=label, Program='/usr/libexec/worker', MachServices={label: True},
                           LaunchEvents=events, RunAtLoad=True)
                (daemons / (label + '.plist')).write_bytes(plistlib.dumps(job))
            subprocess.run([sys.executable, str(Path(__file__).with_name('mkjobs.py')), '--rest',
                            str(root), str(out)], check=True, env=dict(os.environ, ALLOW=''),
                           stdout=subprocess.DEVNULL)
            self.assertFalse((out / 'com.apple.dockaccessoryd.plist').exists())
            for name, triggers in expected.items():
                job = plistlib.loads((out / f'com.apple.{name}.plist').read_bytes())
                self.assertEqual(job.get('LaunchEvents', {}), triggers)
                self.assertNotIn('RunAtLoad', job)

    def test_local_device_name_and_wifi_jobs(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            daemons = root / 'System/Library/LaunchDaemons'
            daemons.mkdir(parents=True)
            out = root / 'jobs'
            lockdown = 'com.apple.mobile.lockdown'
            wifi = 'com.apple.wifip2pd'
            unix = dict(SockFamily='Unix', SockPathName='/var/run/lockdown.sock')
            sockets = dict(MyUnixSocket=unix, MyIPv4Socket=dict(SockFamily='IPv4', SockServiceName='62078'),
                           MyIPv6Socket=dict(SockFamily='IPv6', SockServiceName='62078'))
            jobs = {
                lockdown: dict(ProgramArguments=['/usr/libexec/lockdownd'], Sockets=sockets, RunAtLoad=True,
                               LaunchEvents={'com.apple.iokit.matching': {}}, RemoteServices={'remote': {}}),
                wifi: dict(Program='/usr/libexec/wifip2pd', MachServices={wifi: True}),
            }
            for label, job in jobs.items():
                (daemons / (label + '.plist')).write_bytes(plistlib.dumps(dict(job, Label=label)))
            command = [sys.executable, str(Path(__file__).with_name('mkjobs.py')), str(root), str(out), *jobs]
            subprocess.run(command, check=True, stdout=subprocess.DEVNULL)
            local = plistlib.loads((out / (lockdown + '.plist')).read_bytes())
            self.assertFalse({'LaunchEvents', 'RemoteServices', 'RunAtLoad'} & local.keys())
            self.assertEqual(local['Sockets']['MyUnixSocket'], unix)
            for family, address in [('IPv4', '127.0.0.1'), ('IPv6', '::1')]:
                self.assertEqual(local['Sockets']['My' + family + 'Socket'],
                                 dict(SockFamily=family, SockServiceName='62078', SockNodeName=address))
            peer = plistlib.loads((out / (wifi + '.plist')).read_bytes())
            self.assertEqual(peer['MachServices'], {wifi: True})
            self.assertNotIn('RunAtLoad', peer)
            del sockets['MyIPv6Socket']
            (daemons / (lockdown + '.plist')).write_bytes(plistlib.dumps(dict(jobs[lockdown], Label=lockdown)))
            result = subprocess.run(command, capture_output=True, text=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn('unexpected lockdownd socket layout', result.stderr)

    def test_on_demand_jobs_with_environment_setting(self):
        script = Path(__file__).with_name('mkjobs.py')
        for packed in (None, '1'):
            with self.subTest(packed=packed), tempfile.TemporaryDirectory() as directory:
                root = Path(directory) / 'ios'
                jobs = [('LaunchDaemons', 'com.example.base'),
                        ('LaunchDaemons', 'com.example.worker'),
                        ('LaunchAngels', 'com.example.poster')]
                for kind, label in jobs:
                    folder = root / 'System/Library' / kind
                    folder.mkdir(parents=True, exist_ok=True)
                    program = '/usr/libexec/' + label
                    binary = root / program.lstrip('/')
                    binary.parent.mkdir(parents=True, exist_ok=True)
                    binary.touch()
                    data = dict(Label=label, Program=program, RunAtLoad=True,
                                KeepAlive=True, MachServices={label: True})
                    (folder / (label + '.plist')).write_bytes(plistlib.dumps(data))
                dest = Path(directory) / 'output'
                env = dict(os.environ)
                env.pop('RWA_PACKED16', None)
                if packed is not None:
                    env['RWA_PACKED16'] = packed
                subprocess.run([sys.executable, str(script), '--rest', str(root),
                                str(dest), jobs[0][1]], env=env, check=True,
                               stdout=subprocess.DEVNULL)
                self.assertEqual({p.name for p in dest.iterdir()},
                                 {label + '.plist' for _, label in jobs})
                for index, (_, label) in enumerate(jobs):
                    data = plistlib.loads((dest / (label + '.plist')).read_bytes())
                    self.assertEqual(data['Label'], label)
                    self.assertEqual(data['MachServices'], {label: True})
                    self.assertEqual(data.get('EnvironmentVariables', {}).get('RWA_PACKED16'), packed)
                    if index:
                        self.assertNotIn('RunAtLoad', data)
                        self.assertNotIn('KeepAlive', data)

    def test_rest_retains_photo_fastpass_dependencies(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory) / 'ios'
            daemons = root / 'System/Library/LaunchDaemons'
            daemons.mkdir(parents=True)
            binary = root / 'usr/libexec/worker'
            binary.parent.mkdir(parents=True)
            binary.touch()
            dest = Path(directory) / 'jobs'
            media = 'com.apple.mediaanalysisd'
            cloud = 'com.apple.cloudphotod'
            initial = cloud + '.initialdownload.fastpass'
            maintenance = media + '.photos.maintenance.fastpass'
            scene = media + '.photos.scene.fastpass'
            face = media + '.photos.face.fastpass'
            task = {'NonRepeatingTask': {'FastPassTask': {'ProcessingTaskIdentifiers': ['analysis']}},
                    'RequiresBuddyComplete': True}

            def dependent(identifier):
                return dict(task, Dependencies=[{'DependencyIdentifier': identifier,
                                                 'DependencyType': 'DependencyTypeCompletion'}])

            declarations = {
                cloud: {initial: dict(task, RequiresNetworkConnectivity=True)},
                media: {maintenance: dependent(initial), scene: dependent(maintenance),
                        face: dependent(maintenance)},
                'com.example.other': {initial: task},
            }
            activity = {'com.example.activity': {'Interval': 3600}}
            for label, fastpass in declarations.items():
                events = {'com.apple.xpc.activity': activity,
                          'com.apple.bg.system.task': dict(fastpass, periodic={'Priority': 'Utility'})}
                job = dict(Label=label, Program='/usr/libexec/worker', MachServices={label: True},
                           RunAtLoad=True, LaunchEvents=events)
                (daemons / (label + '.plist')).write_bytes(plistlib.dumps(job))
            subprocess.run([sys.executable, str(Path(__file__).with_name('mkjobs.py')), '--rest',
                            str(root), str(dest)], check=True, stdout=subprocess.DEVNULL)
            for label, fastpass in declarations.items():
                job = plistlib.loads((dest / (label + '.plist')).read_bytes())
                expected = {'com.apple.xpc.activity': activity}
                if label in (media, cloud):
                    expected['com.apple.bg.system.task'] = fastpass
                self.assertEqual(job['LaunchEvents'], expected)
                self.assertNotIn('RunAtLoad', job)

    def test_feature_flag_conditionals(self):
        script = Path(__file__).with_name('mkjobs.py')
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory) / 'ios'
            ff_dir = root / 'System/Library/FeatureFlags/Domain'
            ff_dir.mkdir(parents=True, exist_ok=True)
            (ff_dir / 'AirPlay.plist').write_bytes(plistlib.dumps({
                'airplayd': {'DevelopmentPhase': 'FeatureComplete'},
                'ugl': {'DevelopmentPhase': 'FeatureComplete'},
            }))
            (ff_dir / 'CameraCapture.plist').write_bytes(plistlib.dumps({
                'cameracaptured': {'DevelopmentPhase': 'FeatureComplete'},
            }))
            (ff_dir / 'TextComposer.plist').write_bytes(plistlib.dumps({
                'TextComposerDaemon': {'Enabled': True},
            }))

            daemons = root / 'System/Library/LaunchDaemons'
            daemons.mkdir(parents=True, exist_ok=True)
            for name in ('base', 'airplayd', 'mxd', 'cameracaptured', 'genexp', 'disabled_job'):
                prog = root / 'usr/libexec' / name
                prog.parent.mkdir(parents=True, exist_ok=True)
                prog.touch()

            (daemons / 'com.example.base.plist').write_bytes(plistlib.dumps({
                'Label': 'com.example.base',
                'Program': '/usr/libexec/base',
                'MachServices': {
                    'com.example.base': True,
                    'com.example.legacy': {'#IfFeatureFlagDisabled': 'AirPlay/airplayd', '#Then': True},
                },
            }))
            (daemons / 'com.apple.airplayd.plist').write_bytes(plistlib.dumps({
                'Label': 'com.apple.airplayd',
                'Program': '/usr/libexec/airplayd',
                'MachServices': {
                    'com.apple.coremedia.endpointmanager.xpc': {
                        '#IfFeatureFlagEnabled': 'AirPlay/airplayd', '#Then': True,
                    },
                    'com.apple.airplay.receiver.mediaremote.services': {
                        '#IfFeatureFlagEnabled': 'AirPlay/airplayd',
                        '#Then': {'#IfFeatureFlagEnabled': 'AirPlay/ugl', '#Then': True},
                    },
                },
            }))
            (daemons / 'com.example.mxd.plist').write_bytes(plistlib.dumps({
                'Label': 'com.example.mxd',
                'Program': '/usr/libexec/mxd',
                'MachServices': {
                    'com.example.mxd.core': True,
                    'com.apple.coremedia.endpointmanager.xpc': {
                        '#IfFeatureFlagDisabled': 'AirPlay/airplayd', '#Then': True,
                    },
                },
            }))
            (daemons / 'com.apple.cameracaptured.plist').write_bytes(plistlib.dumps({
                'Label': 'com.apple.cameracaptured',
                'Program': '/usr/libexec/cameracaptured',
                'MachServices': {
                    '#IfFeatureFlagEnabled': 'CameraCapture/cameracaptured',
                    '#Then': {'com.apple.coremedia.capturesource': True},
                },
            }))
            (daemons / 'com.example.genexp.plist').write_bytes(plistlib.dumps({
                'Label': 'com.example.genexp',
                'Program': '/usr/libexec/genexp',
                'MachServices': {
                    'com.example.genexp.session': True,
                    'com.example.textcomp': {
                        '#IfFeatureFlagDisabled': 'TextComposer/TextComposerDaemon',
                        '#Then': True,
                        '#Else': False,
                    },
                },
            }))
            (daemons / 'com.example.disabled.plist').write_bytes(plistlib.dumps({
                'Label': 'com.example.disabled',
                'Program': '/usr/libexec/disabled_job',
                'Disabled': {'#IfFeatureFlagDisabled': 'Missing/Flag', '#Then': True},
                'MachServices': {'com.example.disabled': True},
            }))

            dest = Path(directory) / 'output'
            subprocess.run([sys.executable, str(script), '--rest', str(root),
                            str(dest), 'com.example.base'], check=True, stdout=subprocess.DEVNULL)

            self.assertNotIn('com.example.disabled.plist', {p.name for p in dest.iterdir()})
            base = plistlib.loads((dest / 'com.example.base.plist').read_bytes())
            self.assertEqual(base['MachServices'], {'com.example.base': True})

            airplay = plistlib.loads((dest / 'com.apple.airplayd.plist').read_bytes())
            self.assertEqual(airplay['MachServices'], {
                'com.apple.coremedia.endpointmanager.xpc': True,
                'com.apple.airplay.receiver.mediaremote.services': True,
            })

            mxd = plistlib.loads((dest / 'com.example.mxd.plist').read_bytes())
            self.assertEqual(mxd['MachServices'], {'com.example.mxd.core': True})

            cam = plistlib.loads((dest / 'com.apple.cameracaptured.plist').read_bytes())
            self.assertEqual(cam['MachServices'], {'com.apple.coremedia.capturesource': True})

            genexp = plistlib.loads((dest / 'com.example.genexp.plist').read_bytes())
            self.assertEqual(genexp['MachServices'], {'com.example.genexp.session': True})

    def test_both_commcenter_plists_ship_with_device_tree_conditions(self):
        """launchd picks one of CommCenter's two plists by the device tree's baseband node; both are shipped."""
        script = Path(__file__).with_name('mkjobs.py')
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory) / 'ios'
            daemons = root / 'System/Library/LaunchDaemons'
            daemons.mkdir(parents=True)
            program = '/System/Library/Frameworks/CoreTelephony.framework/Support/CommCenter'
            for path in (program, '/usr/libexec/base'):
                (root / path.lstrip('/')).parent.mkdir(parents=True, exist_ok=True)
                (root / path.lstrip('/')).touch()
            (daemons / 'com.example.base.plist').write_bytes(plistlib.dumps(dict(
                Label='com.example.base', Program='/usr/libexec/base', MachServices={'com.example.base': True})))
            common = {'com.apple.commcenter.xpc': True, 'com.apple.commcenter.coretelephony.xpc': True}
            variants = {
                'com.apple.CommCenter': ('_LimitLoadToDeviceTree',
                                         dict(common, **{'com.apple.CellularPlanDaemon.xpc': True})),
                'com.apple.CommCenter-noncellular': ('_LimitLoadFromDeviceTree', common),
            }
            for name, (key, services) in variants.items():
                (daemons / (name + '.plist')).write_bytes(plistlib.dumps({
                    'Label': 'com.apple.CommCenter', 'ProgramArguments': [program], 'UserName': '_wireless',
                    'KeepAlive': True, 'MachServices': services, key: 'baseband'}))
            dest = Path(directory) / 'output'
            env = dict(os.environ, OSLOG='com.apple.CommCenter')
            subprocess.run([sys.executable, str(script), '--rest', str(root), str(dest), 'com.example.base'],
                           env=env, check=True, stdout=subprocess.DEVNULL)
            for name, (key, services) in variants.items():
                data = plistlib.loads((dest / (name + '.plist')).read_bytes())
                other = ({'_LimitLoadToDeviceTree', '_LimitLoadFromDeviceTree'} - {key}).pop()
                self.assertEqual(data['Label'], 'com.apple.CommCenter')
                self.assertEqual(data[key], 'baseband')
                self.assertNotIn(other, data)
                self.assertEqual(data['MachServices'], services)
                self.assertNotIn('KeepAlive', data)
                # OSLOG names a plist by its file name, so each variant is selected on its own
                self.assertEqual(data.get('EnvironmentVariables', {}).get('OS_ACTIVITY_DT_MODE'),
                                 'YES' if name == 'com.apple.CommCenter' else None)

    def test_imagent_retains_run_at_load_for_sms_notifications(self):
        """com.apple.imagent keeps RunAtLoad and crash-restart KeepAlive under --rest."""
        script = Path(__file__).with_name('mkjobs.py')
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory) / 'ios'
            daemons = root / 'System/Library/LaunchDaemons'
            daemons.mkdir(parents=True)
            imagent_prog = '/System/Library/PrivateFrameworks/IMCore.framework/imagent.app/imagent'
            other_prog = '/usr/libexec/otherd'
            for path in (imagent_prog, other_prog):
                (root / path.lstrip('/')).parent.mkdir(parents=True, exist_ok=True)
                (root / path.lstrip('/')).touch()
            (daemons / 'com.apple.imagent.plist').write_bytes(plistlib.dumps({
                'Label': 'com.apple.imagent',
                'ProgramArguments': [imagent_prog],
                'RunAtLoad': True,
                'KeepAlive': {'SuccessfulExit': False},
                'MachServices': {
                    'com.apple.imagent.embedded.auth': True,
                    'com.apple.usernotifications.delegate.com.apple.MobileSMS': True,
                },
            }))
            (daemons / 'com.example.otherd.plist').write_bytes(plistlib.dumps({
                'Label': 'com.example.otherd',
                'Program': other_prog,
                'RunAtLoad': True,
                'KeepAlive': {'SuccessfulExit': False},
                'MachServices': {'com.example.otherd': True},
            }))
            dest = Path(directory) / 'output'
            subprocess.run([sys.executable, str(script), '--rest', str(root), str(dest)],
                           check=True, stdout=subprocess.DEVNULL)
            imagent = plistlib.loads((dest / 'com.apple.imagent.plist').read_bytes())
            self.assertIs(imagent.get('RunAtLoad'), True)
            self.assertEqual(imagent.get('KeepAlive'), {'SuccessfulExit': False})
            self.assertIn('com.apple.usernotifications.delegate.com.apple.MobileSMS', imagent['MachServices'])
            other = plistlib.loads((dest / 'com.example.otherd.plist').read_bytes())
            self.assertNotIn('RunAtLoad', other)
            self.assertNotIn('KeepAlive', other)

    def test_thermalmonitord_default_blocked_and_optin_explicit_preserves_triggers(self):
        """com.apple.thermalmonitord stays denied under --rest alone, and keeps stock triggers when explicitly named."""
        script = Path(__file__).with_name('mkjobs.py')
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory) / 'ios'
            daemons = root / 'System/Library/LaunchDaemons'
            daemons.mkdir(parents=True)
            prog = root / 'usr/libexec/thermalmonitord'
            prog.parent.mkdir(parents=True, exist_ok=True)
            prog.touch()
            (daemons / 'com.apple.thermalmonitord.plist').write_bytes(plistlib.dumps({
                'Label': 'com.apple.thermalmonitord',
                'ProgramArguments': ['/usr/libexec/thermalmonitord'],
                'KeepAlive': {'SuccessfulExit': False},
                'LaunchEvents': {
                    'com.apple.notifyd.matching': {
                        'com.apple.ManagedConfiguration.profileListChanged': {
                            'Notification': 'com.apple.ManagedConfiguration.profileListChanged',
                        },
                    },
                },
                'MachServices': {
                    'com.apple.thermalMonitor.siriEnabledNote': True,
                    'com.apple.thermalmonitord.watchdog': True,
                },
            }))
            dest_default = Path(directory) / 'default'
            subprocess.run([sys.executable, str(script), '--rest', str(root), str(dest_default)],
                           check=True, stdout=subprocess.DEVNULL)
            self.assertFalse((dest_default / 'com.apple.thermalmonitord.plist').exists())

            dest_optin = Path(directory) / 'optin'
            subprocess.run([sys.executable, str(script), '--rest', str(root), str(dest_optin),
                            'com.apple.thermalmonitord'],
                           check=True, stdout=subprocess.DEVNULL)
            tm = plistlib.loads((dest_optin / 'com.apple.thermalmonitord.plist').read_bytes())
            self.assertEqual(tm.get('KeepAlive'), {'SuccessfulExit': False})
            self.assertIn('com.apple.notifyd.matching', tm.get('LaunchEvents', {}))
            self.assertEqual(set(tm.get('MachServices', {})), {
                'com.apple.thermalMonitor.siriEnabledNote',
                'com.apple.thermalmonitord.watchdog',
            })
            self.assertEqual(tm.get('StandardErrorPath'), '/dev/console')
            self.assertEqual(tm.get('StandardOutPath'), '/dev/console')

    def test_seld_denied_while_reset_and_passd_kept(self):
        """com.apple.seld stays denied (avoiding Mode 3 QueuedXPC hang) while reset/passd stay active."""
        script = Path(__file__).with_name('mkjobs.py')
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory) / 'ios'
            daemons = root / 'System/Library/LaunchDaemons'
            daemons.mkdir(parents=True)
            specs = [
                ('com.apple.seld', '/usr/libexec/seld',
                 {'com.apple.seld.aps': True, 'com.apple.seld.tsmmanager': True}),
                ('com.apple.devicedataresetd', '/usr/libexec/devicedataresetd',
                 {'com.apple.devicedatareset.DeviceDataResetService': True}),
                ('com.apple.passd', '/System/Library/PrivateFrameworks/PassKitCore.framework/passd',
                 {'com.apple.passd.library': True}),
            ]
            for label, prog, services in specs:
                binary = root / prog.lstrip('/')
                binary.parent.mkdir(parents=True, exist_ok=True)
                binary.touch()
                (daemons / f'{label}.plist').write_bytes(plistlib.dumps({
                    'Label': label,
                    'Program': prog,
                    'MachServices': services,
                    'RunAtLoad': True,
                }))

            for tag, allow in (('empty', ''), ('k90_default', 'com.apple.dmd audio bluetooth')):
                dest = Path(directory) / f'out_{tag}'
                subprocess.run([sys.executable, str(script), '--rest', str(root), str(dest)],
                               check=True, env=dict(os.environ, ALLOW=allow),
                               stdout=subprocess.DEVNULL)
                self.assertFalse((dest / 'com.apple.seld.plist').exists(), tag)
                reset_job = plistlib.loads((dest / 'com.apple.devicedataresetd.plist').read_bytes())
                self.assertEqual(reset_job['MachServices'],
                                 {'com.apple.devicedatareset.DeviceDataResetService': True})
                passd_job = plistlib.loads((dest / 'com.apple.passd.plist').read_bytes())
                self.assertEqual(passd_job['MachServices'], {'com.apple.passd.library': True})

            dest_allow = Path(directory) / 'out_allow_seld'
            subprocess.run([sys.executable, str(script), '--rest', str(root), str(dest_allow)],
                           check=True, env=dict(os.environ, ALLOW='com.apple.seld'),
                           stdout=subprocess.DEVNULL)
            self.assertTrue((dest_allow / 'com.apple.seld.plist').exists())

    def test_lskdd_fairplay_and_fileindexerd_denied_while_live_daemons_kept(self):
        """No-SEP crash-loopers (lskdd/lskdP7d/fairplayd.*/fileindexerd) stay denied while live services remain."""
        script = Path(__file__).with_name('mkjobs.py')
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory) / 'ios'
            daemons = root / 'System/Library/LaunchDaemons'
            daemons.mkdir(parents=True)
            ff_dir = root / 'System/Library/FeatureFlags/Domain'
            ff_dir.mkdir(parents=True)
            # Force FileIndexer/IndexerDaemon enabled to prove explicit DENY guards against future flag flips.
            (ff_dir / 'FileIndexer.plist').write_bytes(plistlib.dumps({
                'IndexerDaemon': {'Enabled': True},
            }))

            blocked_specs = [
                ('com.apple.lskdd', '/usr/libexec/lskdd', {'com.apple.lskdd': True},
                 {'_LimitLoadFromDeviceTree': 'device-supports-gf2', 'ThrottleInterval': 0}),
                ('com.apple.lskdP7d', '/usr/libexec/lskdP7d', {'com.apple.lskdd': True},
                 {'_LimitLoadToDeviceTree': 'device-supports-gf2', 'ThrottleInterval': 0}),
                ('com.apple.fairplayd.H2', '/usr/sbin/fairplayd.H2', {'com.apple.fairplayd.versioned': True}, {}),
                ('com.apple.fairplayd.A2', '/usr/sbin/fairplayd.A2', {'com.apple.fairplayd.versioned': True}, {}),
                ('com.apple.fairplayd.T2', '/usr/sbin/fairplayd.T2', {'com.apple.fairplayd.versioned': True}, {}),
                ('com.apple.fileindexerd', '/usr/libexec/fileindexerd', {'com.apple.FileIndexer': True},
                 {'Disabled': {'#Then': True, '#IfFeatureFlagDisabled': 'FileIndexer/IndexerDaemon'}}),
            ]
            kept_specs = [
                ('com.apple.fairplaydeviceidentityd', '/usr/libexec/fairplaydeviceidentityd',
                 {'com.apple.fairplaydeviceidentityd': True}),
                ('com.apple.accessibility.heard', '/usr/libexec/heard',
                 {'com.apple.accessibility.heard': True}),
                ('com.apple.cloudpaird', '/usr/libexec/audioaccessoryd',
                 {'com.apple.BTServer.cloudpairing': True, 'com.apple.AudioAccessoryServices': True}),
            ]
            for label, prog, services, extra in blocked_specs:
                binary = root / prog.lstrip('/')
                binary.parent.mkdir(parents=True, exist_ok=True)
                binary.touch()
                (daemons / f'{label}.plist').write_bytes(plistlib.dumps({
                    'Label': label, 'Program': prog, 'MachServices': services, **extra,
                }))
            for label, prog, services in kept_specs:
                binary = root / prog.lstrip('/')
                binary.parent.mkdir(parents=True, exist_ok=True)
                binary.touch()
                (daemons / f'{label}.plist').write_bytes(plistlib.dumps({
                    'Label': label, 'Program': prog, 'MachServices': services,
                }))

            for tag, allow in (('empty', ''), ('k90_default', 'com.apple.dmd audio bluetooth')):
                dest = Path(directory) / f'out_{tag}'
                subprocess.run([sys.executable, str(script), '--rest', str(root), str(dest)],
                               check=True, env=dict(os.environ, ALLOW=allow),
                               stdout=subprocess.DEVNULL)
                for label, _, _, _ in blocked_specs:
                    self.assertFalse((dest / f'{label}.plist').exists(), f'{tag}: {label}')
                for label, _, services in kept_specs:
                    job = plistlib.loads((dest / f'{label}.plist').read_bytes())
                    self.assertEqual(job['MachServices'], services, f'{tag}: {label}')

    def test_non_ios_variant_plists_filtered_in_rest_mode(self):
        """_LimitLoadToVariant IsDarwinOS/HasFactoryContent plists are excluded in --rest so iOS jobs stay active."""
        script = Path(__file__).with_name('mkjobs.py')
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory) / 'ios'
            daemons = root / 'System/Library/LaunchDaemons'
            daemons.mkdir(parents=True)
            for name in ('sysdiagnosed', 'corerepaird', 'sysmond', 'systemstatusd', 'logd'):
                prog = root / 'usr/libexec' / name
                prog.parent.mkdir(parents=True, exist_ok=True)
                prog.touch()

            plists = {
                'com.apple.sysdiagnose.darwinos.plist': {
                    'Label': 'com.apple.sysdiagnose', 'Program': '/usr/libexec/sysdiagnosed',
                    'MachServices': {'com.apple.sysdiagnose.service.xpc': True},
                    '_LimitLoadToVariant': ['IsDarwinOS'],
                },
                'com.apple.sysdiagnose.plist': {
                    'Label': 'com.apple.sysdiagnose', 'Program': '/usr/libexec/sysdiagnosed',
                    'MachServices': {'com.apple.sysdiagnose.service.xpc': True},
                    '_LimitLoadFromVariant': 'IsDarwinOS',
                },
                'com.apple.corerepaird.darwinos.plist': {
                    'Label': 'com.apple.corerepaird', 'Program': '/usr/libexec/corerepaird',
                    'MachServices': {'com.apple.corerepair': True},
                    '_LimitLoadToVariant': 'IsDarwinOS',
                },
                'com.apple.corerepaird.plist': {
                    'Label': 'com.apple.corerepaird', 'Program': '/usr/libexec/corerepaird',
                    'MachServices': {'com.apple.corerepair': True},
                    '_LimitLoadFromVariant': 'IsDarwinOS',
                },
                'com.apple.sysmond.darwinos.plist': {
                    'Label': 'com.apple.sysmond', 'Program': '/usr/libexec/sysmond',
                    'MachServices': {'com.apple.sysmond': True},
                    '_LimitLoadToVariant': 'IsDarwinOS',
                },
                'com.apple.systemstatusd-nonui.plist': {
                    'Label': 'com.apple.systemstatusd', 'Program': '/usr/libexec/systemstatusd',
                    'MachServices': {'com.apple.systemstatus': True},
                    '_LimitLoadToVariant': 'HasFactoryContent',
                },
                'com.apple.systemstatusd.plist': {
                    'Label': 'com.apple.systemstatusd', 'Program': '/usr/libexec/systemstatusd',
                    'MachServices': {'com.apple.systemstatus': True},
                    '_LimitLoadFromVariant': 'HasFactoryContent',
                },
                'com.apple.logd.plist': {
                    'Label': 'com.apple.logd', 'Program': '/usr/libexec/logd',
                    'MachServices': {'com.apple.logd': True},
                    '_LimitLoadToVariant': 'HasFullLogging',
                },
            }
            for fname, body in plists.items():
                (daemons / fname).write_bytes(plistlib.dumps(body))

            dest = Path(directory) / 'out'
            subprocess.run([sys.executable, str(script), '--rest', str(root), str(dest)],
                           check=True, env=dict(os.environ, ALLOW=''),
                           stdout=subprocess.DEVNULL)
            generated = {p.name for p in dest.iterdir()}
            self.assertEqual(generated, {
                'com.apple.sysdiagnose.plist',
                'com.apple.corerepaird.plist',
                'com.apple.systemstatusd.plist',
                'com.apple.logd.plist',
            })

    def test_mkcache_excludes_jetsamproperties_plists(self):
        """mkcache.py keeps com.apple.jetsamproperties.*.plist out of cache['LaunchDaemons']."""
        mkcache = Path(__file__).with_name('mkcache.py')
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            apple_cache = root / 'apple.plist'
            apple_cache.write_bytes(plistlib.dumps({
                'LaunchDaemons': {'/System/Library/LaunchDaemons/com.apple.old.plist': {'Label': 'com.apple.old'}},
                'VersionNumber': 7,
            }, fmt=plistlib.FMT_BINARY))
            jobs = root / 'LaunchDaemons'
            jobs.mkdir()
            (jobs / 'com.apple.demo.plist').write_bytes(plistlib.dumps({
                'Label': 'com.apple.demo', 'Program': '/usr/libexec/demo',
            }, fmt=plistlib.FMT_BINARY))
            (jobs / 'com.apple.jetsamproperties.V57.plist').write_bytes(plistlib.dumps({
                'Version4': {'System': {'Override': {'Global': {'UserReclaimableLimit': 58}}}},
            }, fmt=plistlib.FMT_BINARY))
            out = root / 'out.plist'
            subprocess.run([sys.executable, str(mkcache), str(apple_cache), str(jobs), str(out)],
                           check=True, stdout=subprocess.DEVNULL)
            cache = plistlib.loads(out.read_bytes())
            self.assertEqual(list(cache['LaunchDaemons'].keys()),
                             ['/System/Library/LaunchDaemons/com.apple.demo.plist'])
            self.assertEqual(cache['VersionNumber'], 7)


if __name__ == '__main__':
    unittest.main()
