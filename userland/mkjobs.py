#!/usr/bin/env python3
"""Copy stock iOS launchd job definitions into the small image, adjusted for the bring-up.

usage: mkjobs.py [--rest] [--root-volume LISTING] IOS_ROOTFS DEST_DIR label...

For every label, IOS_ROOTFS/System/Library/LaunchDaemons/<label>.plist is copied to DEST_DIR with
its standard error sent to the console, which is where a daemon's last words are read (there
is no log viewer or crash reporter yet). For the jobs named in the environment variable OSLOG
("all" for every one) OS_ACTIVITY_DT_MODE is set too, which makes os_log print there as well:
everything the daemon has to say -- SpringBoard alone says a megabyte in half a minute, which
costs time and pushes everybody else out of the log that comes back from the phone.
The program itself must be there at run time; a warning is printed if it will not be.
If the label has no LaunchDaemons entry, its LaunchAngels entry is used with the same
on-demand startup rules as --rest.

Programs are checked against IOS_ROOTFS. For iOS 26, fetch.sh extracts the complete original
root volume. --root-volume uses the paths in a 7z technical listing instead of files under
IOS_ROOTFS. Programs under /System/Cryptexes/OS and /System/Cryptexes/App are always checked
against the corresponding extracted cryptex and cryptex-app directories beside IOS_ROOTFS.

With --rest, the other jobs of iOS follow (their standard error on the console as well, their os_log
only when named in OSLOG), and with them the "launch angels" (System/Library/LaunchAngels: the
applications without an icon that draw parts of the system's own interface in a process of their
own -- the wallpaper, the keyboard, the now playing controls -- and are reached through a Mach
service like a daemon). These jobs retain their Mach services and XPC activities. The two Photos
services also retain their native fast-pass tasks and scheduling criteria. RunAtLoad, KeepAlive
and the remaining startup triggers are removed. Left out: jobs without Mach services (nothing could
ever start them), jobs whose program will not be there at run time, and those in DENY, which
drive hardware that is not there or do things nobody wants here.
"""
import os
import plistlib
import sys

# Substrings of labels -- and two things to know before adding to this list or believing anything in it.
#
# A daemon here may be misbehaving BECAUSE OF ANOTHER ENTRY, so the tuple cannot be judged one line at a
# time. cloudd was the proof: it looked like a daemon that cost the home screen, on the phone as well as in
# QEMU, until it turned out to be retrying com.apple.nsurlsessiond thousands of times because nsurlsessiond
# was itself denied. With that one word gone, cloudd stops spinning and the home screen comes back. Anything
# written below about a daemon was measured against whatever else was denied at the time, which may no longer
# be what is denied now -- when a note here was written before a word came out, retest before trusting it.
#
# And measure against a control from the same afternoon. Every stalled run of mine happened to be later than
# every good one, and another session's QEMU was running on the same machine, so the obvious reading was that
# the machine was loaded rather than that the daemons did it. It was not: one good run sat squarely between
# two stalled ones. A time-ordered pattern is not a cause; put a control next to the thing you changed.
#
# (nsurlsessiond is not among them either, taken out in the sileo2 copy: it is the
# daemon that carries out background URLSession downloads, and without it an application's download never
# starts and never fails -- Sileo sits on "Queued" for ever. It matters here for a second reason, below:
# cloudd spins on it when it is missing.
# mediaserverd is not among them, for all that there is neither sound nor a camera:
# it is where VideoToolbox decodes for every other process, a HEIC picture included; see src/inject_media.c.
# apsd is not among them either: it was left out from the first day without ever being tried, and it is the
# service the rest of the system misses most -- near a third of every "failed lookup" line in the run logs is
# one of 22 daemons asking for com.apple.apsd, and the whole account stack asks before it will do anything.
# It needs no hardware we have not got, and it serves its clients whether or not it reaches a push courier,
# which it never will: the courier wants a device identity rooted in the Secure Enclave this phone has not
# got (apsd -> mobileactivationd, "Device is probably unactivated"), so the push itself stays out of reach.)
# CommCenter has two plists with the same label, com.apple.CommCenter, and both are shipped: launchd loads
# com.apple.CommCenter.plist when the device tree has a "baseband" node (_LimitLoadToDeviceTree) and
# com.apple.CommCenter-noncellular.plist when it has none (_LimitLoadFromDeviceTree). The kernel makes that
# node only with the boot argument bb=1, together with Apple's PCIe baseband services
# (iokit/Kernel/AnnibaleBaseband.cpp in hackios-xnu-kernel); without bb=1 CommCenter runs non-cellular.
# Without CommCenter nothing answers com.apple.commcenter.coretelephony.xpc, SpringBoard's
# SBTelephonyManager takes its call-control failure path once a second and resets the idle timer each
# time ("TelephonyManager:UpdateSB"), so the screen never dimmed or locked by itself
# (kernel-12377-lens2-w55..w59). On kernel-12377-lens2-w60 it ran for minutes without a restart and
# auto-lock fired at 40, 42 and 60 s. It once crash-looped every fifteen seconds on the missing
# AppleIPAppender and AppleBasebandPCI drivers; if that comes back, those two are where it dies.
# (four queries, answers of 159, 842, 200 and 107 bytes), and trustd, geod, maild, gamed, cloudd,
# StocksWidget and nsurlsessiond all open TLS to Apple and Akamai (17.248.214.x, 17.253.39.x,
# 2.16.56.93, 23.11.40.157, 95.100.176.233). "net_test: en0: flags 0x8802" was read 0.1 s into user
# space, before configd had configured it: com.annibale.wifi does that by itself with wifi=1, so a
# scenario must not ask for DHCP again -- only "waitaddr en0 60".
# The storefront question is therefore OPEN, and the next measurement has to be made over a channel
# that does not drop: ssh to the phone (rc.jobs.ssh) and fetch the bag by hand.
# What was measured afterwards, over a channel that does not drop (net_test, waiting out the start):
# THE BAG IS FETCHED FROM THIS PHONE AND THE SERVER DOES HAND OVER A STOREFRONT.
#   fetch https://bag.itunes.apple.com/bag.xml: status 200, 56219 bytes in 0.53 s
#   fetch https://bag.itunes.apple.com/bag.xml: x-set-apple-store-front: 143469-2,8
# (init.itunes.apple.com answers the same.) So the third route is open: no account, no SIM, no
# activation, and Apple still says which storefront this device is in, picked from the address the
# request came from. What does not happen is the store asking: while the App Store is open and
# spinning, appstored opens NO socket at all -- the kernel's connection log for that session names
# net_test, trustd, akd, cloudd, passd, coreidvd, gamed, geod, maild, promotedcontentd,
# familycircled, StocksWidget and mDNSResponder, and neither appstored nor nsurlsessiond. AMS reads
# an empty cache ("Could not fetch initial cached storefront. error = (null)") in the daemon's first
# 40 ms and then stops; 30 s later the client gets "Timed out while waiting for snapshot bag to
# load". The wall is inside AppleMediaServices, not at Apple and not in the network.
# Where to look next, from AMS's own strings (AMSCore::LoadNetworkBagTask): perform() calls
# getAccount() before anything goes out, and the failure strings around it are "Attempted a bag load
# but an account wasn't provided" and "Failed to fetch local account. This will prevent initial bag
# requests from specifying storefront". Those lines are below the level that OS_ACTIVITY_DT_MODE
# prints, which is why nothing is seen; amsaccountsd is up and serving (it logs appstored's XPC
# connection and its AMSDCookieService.getCookies transactions), so the account layer answers at
# least that much.
# The two services below are still the ones appstored cannot find, but they are no longer the story:
#   com.apple.commcenter.coretelephony.xpc -- the SIM's country, through CommCenter, which runs here
#     without a SIM or a modem and so has no country to give (see above);
#   com.apple.mobileactivationd -- the activation record's region. That binary carries RegionCode,
#     RegionInfo and subscriberCountryCodeDidChange:, and it is rooted in a Secure Enclave this phone
#     has not got.
# (Still worth knowing, and unaffected: the setup assistant is not the missing piece, since this port refuses it
# (src/inject_sb.c forces -[SBSetupManager _setSetupRequiredReason:] to 0) -- it is not. We already ship
# com.apple.purplebuddy.plist with SetupDone = True, MobileGestalt already answers RegionInfo = LL/A, and
# a region is not a storefront. AMS has no country-to-storefront path to feed either: every countryCode
# selector in AppleMediaServices derives the country FROM the bag (_countryCodeFromBag:), and the bag
# cannot be fetched without a storefront -- AMSBagNetworkTask takes one as an argument. AMSDefaults holds
# storefrontSuffixes, not a storefront. So there is no file that can be shipped to fake this: it needs
# CommCenter working or an account signed in, and signing in is not a decision to be taken here.
# The one stall that looked like a second cause was the same cause. ALLOW="syncdefaultsd appstored" lost the
# home screen too (77 processes, no widgets) with no retry storm at all, which seemed to rule nsurlsessiond
# out -- but that run was built before nsurlsessiond came out of this tuple. Built again with it there, the
# same pair reaches 112 processes and 15 widget and poster processes, PosterBoard among them. So every stall
# measured in this group traces to the one missing daemon, and nothing here needs a second explanation.
# The thing that nearly hid it: the storm is cloudd's alone. syncdefaultsd and appstored do not spin on
# nsurlsessiond -- they simply wait on something that waits on it -- so "no retry storm" was not evidence of
# a different cause. Absence of the symptom is not absence of the illness.
# syncdefaultsd (com.apple.kvsd) is out on its own merits. It serves cloudkeychainproxy3 its store, then
# aborts inside changeTokenForStoreWithConfiguration:reply: with
#   *** Terminating app due to uncaught exception 'NSInvalidArgumentException',
#       reason: '*** -[NSURL initFileURLWithPath:isDirectory:]: nil string parameter'
# -- it is building a file URL for a directory it was given as nil. The likely one is the SyncedPreferences
# directory it asks for by name ("uncontainerizedSyncedPreferencesDirectoryURL"). Two candidates were
# followed and both are ruled out, so nobody need follow them again.
#   Not a missing directory of mobile's. build.sh can make an empty one with a d line in var.skel, as it
#     does for /var/root/.ssh; with /private/var/mobile/Library/SyncedPreferences created at boot,
#     syncdefaultsd aborts in the same place with the same exception.
#   Not a container lookup either. Running with containermanagerd's own log on, syncdefaultsd never asks
#     it anything: every request in the session comes from lsd. So _container_create_or_lookup_path is
#     not where the nil is born.
# What it looks like instead: the URL is per bundle, and it comes back nil for whichever bundle the
# migration pass happens to reach. syncdefaultsd walks 686 of them ("Checking for plist URLs from bundle:
# ..."), and the one it dies after is a different bundle every run -- com.apple.PaperBoard.LegacyPoster in
# one, com.apple.exchangesyncexpress.framework.EASOAuthService in another -- so it is not one bad bundle.
# It also aborts on the cloudkeychainproxy3 store registration with no bundle in hand at all. Whatever
# supplies a bundle's SyncedPreferences path is empty here, for bundles at large; that is not two lines of
# var.skel, and guessing directories is the wrong tool for it.
# bird and duetexpertd were shipped as well and nothing ever asked for them in a bare boot (no spawn, no
# lookup), so they are still untested rather than known good; they need a session with applications.
# mobileactivationd came out of this tuple the same way apsd did: it had been denied since the first day
# and never tried, and appstored was the one asking (four failed lookups a session, and "[HRNSupport]
# Failed to copy activation record ... MobileActivation.ErrorDomain Code=-1 IPC Error" twenty times from
# every thread that touches a bag). With it in, started on demand: no failed lookups at all, no crash and
# no loop (one spawn a session, 199-200 processes against 198 without it), and the account layer gets an
# answer instead of a broken pipe -- Code=-8 "Device is not activated: Unactivated". That is as far as it
# can go here: the daemon says "Failed to bump UIK: 0xe00002c7" because the activation chain wants a
# Secure Enclave this phone has not got. It does NOT unblock the store: with it in, the bag is still
# never fetched. It is worth keeping for the answer, not for the store.
# (nsurlsessiond is not among them either, for all that it belongs to the same family of Apple's own
# services: it is the daemon that carries out background URLSession downloads,
# and without it an application's download never starts and never fails -- Sileo sits on "Queued"
# for ever, see «Sileo» in README.md.)
# (mediaserverd is not among them, for all that there is neither sound nor a camera:
# it is where VideoToolbox decodes for every other process, a HEIC picture included; see src/inject_media.c.)
DENY = ('watchdog', 'wifi', 'WiFi', 'bluetooth', 'BTServer', 'softwareupdate',
        'datamigrator', 'backupd', 'thermalmonitord', 'nfcd', 'biometrickitd', 'pearld',
        'obliterat', 'storage_mounter', 'com.apple.fud', 'sepd', 'seputil', 'ReportCrash',
        'lockdown', 'audio', 'jetsamproperties',
        'purplebuddy', 'restore', 'usb', 'dockaccessoryd',
        'bird',
        # these start, crash and are asked for again, over and over. (aggregated, which was among them, is where
        # iOS 16 keeps its power log -- com.apple.powerlog.plxpclogger.xpc and the rest -- that Settings > Battery
        # waits for; it now runs through a session.)
        'homed', 'routined', 'duetexpertd', 'com.apple.dmd', 'syncdefaultsd', 'photoanalysisd',
        'nearbyd',
        # fairplayd.* (H2 on iPhone, A2 on iPad, T2 on Apple TV) requires FairPlayIOKit (absent here)
        # and exits immediately while launchd keeps com.apple.fairplayd.versioned / HostSpecialPort 17
        # receive rights alive, hanging locationd SAPInit MIG 5395 -> passd -> Passbook;
        # fairplaydeviceidentityd remains allowed below.
        'fairplayd.H2', 'fairplayd.A2', 'fairplayd.T2',
        # lskdd and lskdP7d (FairPlay Live Streaming Key Delivery Daemon, paired on device-supports-gf2)
        # both register MachServices com.apple.lskdd with ThrottleInterval=0 and require absent
        # FairPlayIOKitUserClient / SEP. Without SEP they exit immediately while launchd holds the
        # receive right open, stalling mediaplaybackd HLS setup until CoreMedia's 100 s XPC watchdog.
        'com.apple.lskdd', 'com.apple.lskdP7d',
        # fileindexerd probes unsupported APFS/HFS volume fsctls and EndpointSecurity and aborts with
        # ENODEV. 23G90 currently disables it via FileIndexer/IndexerDaemon, so denying it explicitly
        # prevents future feature-flag flips from re-enabling boot-time crash loops.
        'com.apple.fileindexerd',
        # com.apple.seld manages Apple Stockholm eSE hardware and depends on com.apple.nfcd (denied above).
        # Without nfcd, NearField keeps hwSupport=0 (neither Supported=2 nor None=4), so seld still listens
        # on com.apple.seld.tsmmanager and queues deleteAllWalletAppletsAndCleanupWithTSMWithCompletion: in
        # _delayedXPCRequests forever, hanging Mode 3 Reset All Settings (DDRTaskEraseWalletPasses -> passd).
        'com.apple.seld')

# cameracaptured and fontservicesd must not be blocked:
# - cameracaptured allows on-demand camera capture service for Control Center and Camera.
# - fontservicesd allows WebContent/Safari to register dynamic web fonts (e.g. YouTube icon/web fonts).
assert not any(word in 'com.apple.cameracaptured' for word in DENY), "cameracaptured must not be in DENY"
assert not any(word in 'com.apple.fontservicesd' for word in DENY), "fontservicesd must not be in DENY"
assert not any(word in 'com.apple.locationd' for word in DENY), "locationd must not be in DENY"
assert not any(word in 'com.apple.weatherd' for word in DENY), "weatherd must not be in DENY"
assert not any(word in 'com.apple.timed' for word in DENY), "timed must not be in DENY"
assert not any(word in 'com.apple.mDNSResponder' for word in DENY), "mDNSResponder must not be in DENY"
assert not any(word in 'com.apple.geod' for word in DENY), "geod must not be in DENY"
assert not any(word in 'com.apple.fairplaydeviceidentityd' for word in DENY), "fairplaydeviceidentityd must not be in DENY"
assert not any(word in 'com.apple.nsurlsessiond' for word in DENY), "nsurlsessiond must not be in DENY"
assert not any(word in 'com.apple.akd' for word in DENY), "akd must not be in DENY"
assert not any(word in 'com.apple.avconferenced' for word in DENY), "avconferenced must not be in DENY"
assert not any(word in 'com.apple.mobileassetd' for word in DENY), "mobileassetd must not be in DENY"
assert not any(word in 'com.apple.devicedataresetd' for word in DENY), "devicedataresetd must not be in DENY"
assert not any(word in 'com.apple.passd' for word in DENY), "passd must not be in DENY"
assert not any(word in 'com.apple.accessibility.heard' for word in DENY), "heard must not be in DENY"
assert not any(word in 'com.apple.cloudpaird' for word in DENY), "cloudpaird must not be in DENY"
assert not any(word in 'com.apple.CommCenter' for word in DENY), "CommCenter must not be in DENY"
assert not any(word in 'com.apple.sysdiagnose' for word in DENY), "sysdiagnose must not be in DENY"
assert not any(word in 'com.apple.systemstatusd' for word in DENY), "systemstatusd must not be in DENY"

# Variant-only plists that never load on standard UI iOS and would sort before and shadow the real
# iOS plist of the same Label (e.g. com.apple.sysdiagnose.darwinos.plist before com.apple.sysdiagnose.plist).
NON_IOS_VARIANTS = frozenset(('IsDarwinOS', 'HasFactoryContent'))

# ALLOW="word ..." in the environment lets jobs through that DENY would stop: for trying one out
DENY = tuple(word for word in DENY if word not in os.environ.get('ALLOW', '').split())

args = sys.argv[1:]
rest = '--rest' in args
root_volume = None              # the listing of the whole iOS volume, when that volume is the root
if '--root-volume' in args:
    i = args.index('--root-volume')
    root_volume = args[i + 1]
    del args[i:i + 2]
args = [a for a in args if a != '--rest']
src_root, dest, labels = args[0], args[1], args[2:]
oslog = os.environ.get('OSLOG', '').split()
src = f'{src_root}/System/Library/LaunchDaemons'
# A program in a cryptex -- on a device a volume of its own, grafted at /System/Cryptexes/NAME (eight of
# Safari's daemons are in the App cryptex) -- is looked for where fetch.sh unpacked that cryptex, beside
# the root filesystem; the images have it at the same place (build.sh).
CRYPTEXES = {'/System/Cryptexes/OS/': 'cryptex', '/System/Cryptexes/App/': 'cryptex-app'}
_OMIT = object()


def load_feature_flags(rootfs):
    """Load Domain/Feature flags from System/Library/FeatureFlags/Domain/*.plist."""
    flags = {}
    domain_dir = os.path.join(rootfs, 'System/Library/FeatureFlags/Domain')
    if not os.path.isdir(domain_dir):
        return flags
    for name in sorted(os.listdir(domain_dir)):
        if not name.endswith('.plist'):
            continue
        domain = name[:-len('.plist')]
        with open(os.path.join(domain_dir, name), 'rb') as f:
            data = plistlib.load(f)
        if not isinstance(data, dict):
            continue
        for feat, entry in data.items():
            enabled = False
            if isinstance(entry, dict):
                if 'Enabled' in entry:
                    enabled = bool(entry['Enabled'])
                elif entry.get('DevelopmentPhase') == 'FeatureComplete':
                    enabled = True
            elif isinstance(entry, bool):
                enabled = entry
            flags[f'{domain}/{feat}'] = enabled
    return flags


def resolve_feature_flags(node, flags):
    """Evaluate #IfFeatureFlagEnabled / #IfFeatureFlagDisabled (#Then / #Else) recursively."""
    if isinstance(node, dict):
        if '#IfFeatureFlagEnabled' in node or '#IfFeatureFlagDisabled' in node:
            if '#IfFeatureFlagEnabled' in node:
                cond = flags.get(node['#IfFeatureFlagEnabled'], False)
            else:
                cond = not flags.get(node['#IfFeatureFlagDisabled'], False)
            branch = '#Then' if cond else '#Else'
            if branch not in node:
                return _OMIT
            return resolve_feature_flags(node[branch], flags)
        out = {}
        for k, v in node.items():
            rv = resolve_feature_flags(v, flags)
            if rv is not _OMIT:
                out[k] = rv
        return out
    if isinstance(node, list):
        out = []
        for item in node:
            rv = resolve_feature_flags(item, flags)
            if rv is not _OMIT:
                out.append(rv)
        return out
    return node


def is_non_ios_variant(job):
    """Return True when _LimitLoadToVariant restricts a job to non-UI/DarwinOS variants."""
    variant = job.get('_LimitLoadToVariant')
    if isinstance(variant, str):
        return variant in NON_IOS_VARIANTS
    if isinstance(variant, list):
        return bool(variant) and any(v in NON_IOS_VARIANTS for v in variant)
    return False


def normalize_job_plist(job, flags):
    job = resolve_feature_flags(job, flags)
    ms = job.get('MachServices')
    if isinstance(ms, dict):
        job['MachServices'] = {k: v for k, v in ms.items() if v is not False}
    return job


FEATURE_FLAGS = load_feature_flags(src_root)


def volume_paths(listing, _cache={}):
    """Every path in a 7z technical listing of the iOS root filesystem image, without a leading slash."""
    if listing not in _cache:
        _cache[listing] = {line[len('Path = '):].strip()
                           for line in open(listing, errors='replace') if line.startswith('Path = ')}
    return _cache[listing]


def present(program):
    for prefix, unpacked in CRYPTEXES.items():
        if program.startswith(prefix):
            return os.path.isfile(os.path.join(os.path.dirname(os.path.abspath(src_root)), unpacked,
                                               program[len(prefix):]))
    if root_volume:
        return program.lstrip('/') in volume_paths(root_volume)
    return os.path.isfile(f'{src_root}{program}')


angels = f'{src_root}/System/Library/LaunchAngels'
startup_triggers = ('RunAtLoad', 'KeepAlive', 'StartInterval', 'StartCalendarInterval', 'WatchPaths',
                    'QueueDirectories', 'StartOnMount', 'LaunchEvents')
os.makedirs(dest, exist_ok=True)
for label in labels:
    path = f'{src}/{label}.plist'
    is_angel = not os.path.isfile(path)
    if is_angel:
        path = f'{angels}/{label}.plist'
    with open(path, 'rb') as f:
        job = normalize_job_plist(plistlib.load(f), FEATURE_FLAGS)
    if is_angel:
        for key in startup_triggers:
            job.pop(key, None)
    job['StandardErrorPath'] = '/dev/console'
    # ... and the standard output with it, which launchd otherwise sends to /dev/null. That
    # default cost two nights of reading: the Metal driver says every one of its refusals with
    # printf, so inside a daemon each one was written to nowhere, and a log with no refusal in
    # it looked like a log with nothing refused. chronod aborts in RenderBox asking for a
    # render pipeline and says not a word about why; SpringBoard did the same in Siri's orb.
    job['StandardOutPath'] = '/dev/console'
    # One experiment at a time, carried to every job because the thing being measured is what
    # Apple's own compositor draws. RWA_PACKED16=1 makes the compiler library serve Metal's four
    # 16-bit packed colour formats on a channel order that was READ off the format names and
    # never measured; declining them is the honest default and is what the library does without
    # it. The boot of 22 October showed what declining costs: SpringBoard's icons stopped being
    # drawn, because its layers ask for one of those formats and a refused texture is a layer
    # that never appears.
    for env_name in ('RWA_PACKED16', 'WEBKIT_FONT_SANDBOX_UNBLOCK', 'FONT_SERVICES_UNBLOCKED'):
        if os.environ.get(env_name):
            job.setdefault('EnvironmentVariables', {})[env_name] = os.environ[env_name]
    if 'fontservices' in label or 'WebContent' in label:
        job.setdefault('EnvironmentVariables', {})['FONT_SERVICES_UNBLOCKED'] = '1'
    # a job that is named is wanted, whatever hardware it says it is for: wifid's asks for a node "wlan" in the
    # device tree, which the loader's tree does not have yet
    job.pop('_LimitLoadToDeviceTree', None)
    if 'all' in oslog or label in oslog:
        job.setdefault('EnvironmentVariables', {})['OS_ACTIVITY_DT_MODE'] = 'YES'
    if label == 'com.apple.timed':
        job['RunAtLoad'] = True
        job['KeepAlive'] = {'SuccessfulExit': False}
    if label == 'com.apple.imagent':
        # imagent registers with CoreTelephony on startup to receive incoming SMS and post local
        # MobileSMS banners; stock iOS 26 runs it with RunAtLoad=True and KeepAlive on crash.
        job['RunAtLoad'] = True
        job['KeepAlive'] = {'SuccessfulExit': False}
    if label == 'com.apple.mobile.lockdown':
        # Preferences uses the Unix socket. Without both inherited IP sockets
        # 23G90 lockdownd creates its own wildcard listeners.
        sockets = job['Sockets']
        if set(sockets) != {'MyUnixSocket', 'MyIPv4Socket', 'MyIPv6Socket'}:
            raise ValueError('unexpected lockdownd socket layout')
        sockets['MyIPv4Socket']['SockNodeName'] = '127.0.0.1'
        sockets['MyIPv6Socket']['SockNodeName'] = '::1'
        for key in ('RemoteServices', 'LaunchEvents', 'RunAtLoad'):
            job.pop(key, None)
    with open(f'{dest}/{label}.plist', 'wb') as f:
        plistlib.dump(job, f, fmt=plistlib.FMT_BINARY)
    program = job.get('Program') or job['ProgramArguments'][0]
    missing = '' if present(program) else ('   (NOT on the iOS volume!)' if root_volume
                                           else '   (NOT in the system image!)')
    print(f'  job {label}: {program}{missing}')

if rest:
    count = 0
    rest_jobs = [(src, name) for name in sorted(os.listdir(src))]
    if os.path.isdir(angels):
        rest_jobs += [(angels, name) for name in sorted(os.listdir(angels))]
    for directory, name in rest_jobs:
        label = name[:-len('.plist')]
        if not name.endswith('.plist') or label in labels or any(word in label for word in DENY):
            continue
        with open(f'{directory}/{name}', 'rb') as f:
            job = normalize_job_plist(plistlib.load(f), FEATURE_FLAGS)
        program = job.get('Program') or (job.get('ProgramArguments') or [''])[0]
        if job.get('Disabled') is True or is_non_ios_variant(job) or not job.get('MachServices') or not present(program):
            continue
        # The XPC activities a job declares under LaunchEvents stay: a job that checks in with
        # XPC_ACTIVITY_CHECK_IN reads its criteria from them. With them taken out, osanalyticshelper's
        # check-in got no criteria dictionary and stopped in libxpc's xpc_dictionary_get_int64 each
        # time it started (docs/analysis/2026-11-09-crash-reports.md in the top-level repository).
        events = job.get('LaunchEvents') or {}
        retained = {}
        if events.get('com.apple.xpc.activity'):
            retained['com.apple.xpc.activity'] = events['com.apple.xpc.activity']
        # On 23G90 accessoryd owns the iAP2 transport. Leave USB and NFC
        # matching off while preserving the stock wireless CarPlay triggers.
        if label == 'com.apple.accessoryd' and 'com.apple.accessoryd.btServiceMatching' in events:
            retained['com.apple.accessoryd.btServiceMatching'] = events['com.apple.accessoryd.btServiceMatching']
        if label == 'com.apple.carkitd':
            connections = events.get('com.apple.bluetooth.connections', {})
            if 'CarPlay' in connections:
                retained['com.apple.bluetooth.connections'] = {'CarPlay': connections['CarPlay']}
        if label in ('com.apple.carkitd', 'com.apple.caraccessoryd'):
            notifications = events.get('com.apple.notifyd.matching', {})
            attached = 'com.apple.carkit.carplay-attached'
            if attached in notifications:
                retained['com.apple.notifyd.matching'] = {attached: notifications[attached]}
        # nsurlsessiond uses this event to wake weatherd for its background sessions.
        if label == 'com.apple.weatherd' and events.get('com.apple.nsurlsessiond-events'):
            retained['com.apple.nsurlsessiond-events'] = events['com.apple.nsurlsessiond-events']
        # dasd resolves the Photos fast-pass completion chain across these two jobs.
        if label in ('com.apple.cloudphotod', 'com.apple.mediaanalysisd'):
            fastpass = {name: task for name, task in events.get('com.apple.bg.system.task', {}).items()
                        if 'FastPassTask' in task.get('NonRepeatingTask', {})}
            if fastpass:
                retained['com.apple.bg.system.task'] = fastpass
        for key in startup_triggers:
            job.pop(key, None)
        # spaceattributiond gates on DeviceTree filesystems:e-apfs, which cannot be advertised
        # without triggering usermanagerd's e-APFS earlyboot disknode panic on MiniAPFS.
        if label == 'com.apple.spaceattributiond':
            job.pop('_LimitLoadToDeviceTree', None)
        if retained:
            job['LaunchEvents'] = retained
        if label == 'com.apple.timed':
            job['RunAtLoad'] = True
            job['KeepAlive'] = {'SuccessfulExit': False}
        if label == 'com.apple.imagent':
            # imagent registers with CoreTelephony on startup to receive incoming SMS and post local
            # MobileSMS banners; stock iOS 26 runs it with RunAtLoad=True and KeepAlive on crash.
            job['RunAtLoad'] = True
            job['KeepAlive'] = {'SuccessfulExit': False}
        job['StandardErrorPath'] = '/dev/console'
        job['StandardOutPath'] = '/dev/console'
        # One experiment at a time, carried to every job because the thing being measured is what
        # Apple's own compositor draws. RWA_PACKED16=1 makes the compiler library serve Metal's four
        # 16-bit packed colour formats on a channel order that was READ off the format names and
        # never measured; declining them is the honest default and is what the library does without
        # it. The boot of 22 October showed what declining costs: SpringBoard's icons stopped being
        # drawn, because its layers ask for one of those formats and a refused texture is a layer
        # that never appears.
        for env_name in ('RWA_PACKED16', 'WEBKIT_FONT_SANDBOX_UNBLOCK', 'FONT_SERVICES_UNBLOCKED'):
            if os.environ.get(env_name):
                job.setdefault('EnvironmentVariables', {})[env_name] = os.environ[env_name]
        if 'fontservices' in label or 'WebContent' in label:
            job.setdefault('EnvironmentVariables', {})['FONT_SERVICES_UNBLOCKED'] = '1'
        if label in oslog:
            job.setdefault('EnvironmentVariables', {})['OS_ACTIVITY_DT_MODE'] = 'YES'
        with open(f'{dest}/{name}', 'wb') as f:
            plistlib.dump(job, f, fmt=plistlib.FMT_BINARY)
        count += 1
    print(f'  ... and {count} more on-demand jobs')
