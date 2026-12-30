# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Generate Data overlay entries from seed settings and the original preference files."""
import datetime
import hashlib
import os
from pathlib import Path
import plistlib
import re
import tomllib
import uuid

LOGIN = 'Library/Preferences/com.apple.loginwindow.plist'
DISABLED_DIR = 'private/var/db/com.apple.xpc.launchd'
DISABLED = DISABLED_DIR + '/disabled.plist'
USERS = 'private/var/db/dslocal/nodes/Default/users'
STAFF = 'private/var/db/dslocal/nodes/Default/groups/staff.plist'
ADMIN = 'private/var/db/dslocal/nodes/Default/groups/admin.plist'
SETUP = 'Library/Managed Preferences/com.apple.SetupAssistant.managed.plist'
# The same relative path holds the system-wide and each account's global preferences.
GLOBAL = 'Library/Preferences/.GlobalPreferences.plist'
HITOOLBOX = 'Library/Preferences/com.apple.HIToolbox.plist'
TEMPLATE = 'Library/User Template'
# loginwindow keeps the password delay after display sleep or the screen saver as the keybag grace
# period. Without a keybag (no Secure Enclave here) it derives the delay from com.apple.screensaver
# askForPassword/askForPasswordDelay only while its oneTimeSSMigrationComplete default reads false,
# else it locks immediately. ManagedClient rebuilds /Library/Managed Preferences from directory MCX at
# startup and login, so the forced false lives in the local directory, on the "guest" computer record,
# which applies to a machine without a record of its own. The delay itself stays macOS's own.
COMPUTERS = 'private/var/db/dslocal/nodes/Default/computers'
SKIP_PANES = (
    'Accessibility AdditionalPrivacySettings Appearance AppleID AppStore Biometric Diagnostics '
    'DisplayTone EnableLockdownMode FileVault iCloudDiagnostics iCloudStorage Intelligence Location '
    'OSShowcase Privacy Restore Safety ScreenTime Siri SoftwareUpdate TermsOfAddress TextSize TOS '
    'TouchIDPrompt UnlockWithWatch Wallpaper Welcome'
).split()

# Keep cryptexd enabled (aligned with erhai / Z53 B7) to avoid secinitd lookup churn.
OFFLINE_SERVICES = ()

# Jobs that do harm when they run on this tablet (aligned with erhai 0.14.0 7e91e2a/e41017e):
# system-domain labels, and labels after gui/ for each account's session.
# gui/com.apple.campo intentionally stays enabled so Spotlight and Applications keep working.
JOBS = [line.split('#', 1)[0].strip() for line in Path(__file__).with_name('disabled-jobs').read_text().splitlines()]
DESKTOP_DISABLED = tuple(job for job in JOBS if job and not job.startswith('gui/'))
USER_DISABLED = tuple(job.removeprefix('gui/') for job in JOBS if job.startswith('gui/'))
# Mac Blue: a still picture (no light, dark or solar variants), avoiding WallpaperAerialsExtension (~164 MB, ~100 MB GPU).
WALLPAPER = 'file:///System/Library/Desktop%20Pictures/Mac%20Blue.heic'
WALLPAPER_INDEX = 'Library/Application Support/com.apple.wallpaper/Store/Index.plist'


# Setup Assistant asks for the language first. Skipping it, the seed applies the recipe's language
# (default Simplified Chinese) where the assistant leaves it: AppleLanguages and AppleLocale in the
# system-wide domain, which the login window and accounts without their own value read, and in the
# account's domain; the account's home comes from the matching localized user template.
LANGUAGE = 'zh-Hans'
LOCALES = {'zh-Hans': 'zh_CN', 'en': 'en_US'}
# Localized user templates that still carry pre-ISO folder names.
LEGACY_TEMPLATES = {'en': 'English', 'ja': 'Japanese', 'fr': 'French', 'de': 'German',
                    'es': 'Spanish', 'it': 'Italian', 'nl': 'Dutch'}
# Input method modes enabled beside the ABC layout, which stays selected. The switching keys stay
# the ones the localized template and the input method define.
INPUT_MODES = {'zh-Hans': ('com.apple.inputmethod.SCIM', 'com.apple.inputmethod.SCIM.ITABC')}
# The time zone Setup Assistant would set from the location, by the locale's region (recipe key time_zone overrides).
# Unlocking Date & Time in System Settings needs Apple's credential manager, which this hardware lacks, so a wrong
# default could not be changed there.
TIME_ZONES = {'CN': 'Asia/Shanghai'}
SYMLINK = 0o120755
ABC = {'InputSourceKind': 'Keyboard Layout', 'KeyboardLayout ID': 252, 'KeyboardLayout Name': 'ABC'}


def skips_setup(settings):
    return settings.get('skip_setup', bool(settings.get('user')))


def localization(settings):
    """AppleLanguages, AppleLocale and the user template folders to try, for the recipe's language."""
    language = settings.get('language', LANGUAGE)
    locale = settings.get('locale', LOCALES.get(language, ''))
    parts = re.fullmatch(r'[a-z]{2,3}(?:[-_][A-Z][a-z]{3})?_([A-Z]{2})', locale)
    if not re.fullmatch(r'[a-z]{2,3}(?:-[A-Z][a-z]{3})?', language) or not parts:
        raise ValueError(f'set language and locale, as in zh-Hans and zh_CN (got {language!r}, {locale!r})')
    base, region = language.split('-')[0], parts[1]
    languages = [f'{language}-{region}'] + ([] if base == 'en' else [f'en-{region}'])
    templates = [f'{locale}.lproj', f'{base}.lproj', f'{LEGACY_TEMPLATES.get(base, base)}.lproj']
    return languages, locale, list(dict.fromkeys(templates))


def user_templates(settings):
    """Localized user template folders for the seeded home, first present wins; English.lproj after them."""
    return localization(settings)[2] if skips_setup(settings) else []


def input_sources(language):
    if language not in INPUT_MODES:
        return None
    bundle, mode = INPUT_MODES[language]
    enabled = [ABC, {'Bundle ID': bundle, 'InputSourceKind': 'Keyboard Input Method'},
               {'Bundle ID': bundle, 'Input Mode': mode, 'InputSourceKind': 'Input Mode'}]
    return {'AppleEnabledInputSources': enabled, 'AppleSelectedInputSources': [ABC],
            'AppleCurrentKeyboardLayoutInputSourceID': 'com.apple.keylayout.ABC'}


def forced(domain, values):
    """Directory MCX that ManagedClient composites into forced (managed) preferences."""
    return forced_many((domain, values))


def forced_many(pairs):
    """Multiple domains in one directory MCX record."""
    settings = {'mcx_application_data': {d: {'Forced': [{'mcx_preference_settings': v}]} for d, v in pairs}}
    return {'mcx_settings': [plistlib.dumps(settings).decode()],
            'mcx_flags': [plistlib.dumps({'has_mcx_settings': True}).decode()]}


# Force the no-lock policy at the managed-preferences layer, so runtime rewrites of
# com.apple.screensaver / com.apple.loginwindow cannot re-enable the lock screen.
KEYBAG_GRACE = forced_many((
    ('com.apple.loginwindow', {
        'oneTimeSSMigrationComplete': False,
        'DisableScreenLockImmediate': True,
        'autoLoginUserScreenLocked': False,
    }),
    ('com.apple.screensaver', {
        'askForPassword': False,
        'askForPasswordDelay': 0,
        'idleTime': 0,
    }),
))


def keybag_grace():
    """Let the stock screen lock delay apply without a keybag (see the note above); macOS's own values stay."""
    guest = dict(name=['guest'], generateduid=[str(uuid.uuid4()).upper()], **KEYBAG_GRACE)
    yield COMPUTERS + '/guest.plist', plistlib.dumps(guest, fmt=plistlib.FMT_BINARY), 0o600, 0, 0


def launchd_overrides(settings, previous, jobs=DESKTOP_DISABLED):
    original = plistlib.loads(previous) if previous is not None else {}
    disabled = original.copy()
    disabled.update(dict.fromkeys(jobs, True))
    # Older desktop seeds disabled the service that supplies Safari's default media route,
    # disabled apsd before networking and /product/sub-product-type were in place,
    # and disabled cryptexd (which compounded secinitd lookup churn).
    for job in ('com.apple.audiomxd', 'com.apple.apsd', 'com.apple.security.cryptexd'):
        if disabled.get(job) is True:
            del disabled[job]
    if settings.get('disable_fskitd', False):
        disabled['com.apple.filesystems.fskitd'] = True
    else:
        # Older Data seeds disabled FSKit even when the kernel provided lifs.
        disabled.pop('com.apple.filesystems.fskitd', None)
    if disabled == original:
        return previous
    return plistlib.dumps(disabled, fmt=plistlib.FMT_BINARY)


def wallpaper_index(now):
    """WallpaperAgent's store with the still picture on every display and space; the screen saver stays macOS's."""
    image = {'type': 'imageFile', 'url': {'relative': WALLPAPER}}
    choice = {'Configuration': plistlib.dumps(image, fmt=plistlib.FMT_BINARY), 'Files': [{'relative': WALLPAPER}],
              'Provider': 'com.apple.wallpaper.choice.image'}
    desktop = {'Content': {'Choices': [choice], 'Shuffle': '$null'}, 'LastSet': now, 'LastUse': now}
    index = {'AllSpacesAndDisplays': {'Desktop': desktop, 'Type': 'individual'}, 'Displays': {}, 'Spaces': {}}
    return plistlib.dumps(index, fmt=plistlib.FMT_BINARY)


def files(settings, originals):
    """Yield (path, bytes, mode, uid, gid) for an optional local desktop account."""
    def updated(path, additions, mode=0o644, uid=0, gid=0):
        values = plistlib.loads(originals[path]) if path in originals else {}
        values.update(additions)
        return path, plistlib.dumps(values, fmt=plistlib.FMT_BINARY), mode, uid, gid

    previous = originals.get(DISABLED)
    disabled = launchd_overrides(settings, previous)
    if disabled != previous:
        yield DISABLED, disabled, 0o644, 0, 0
    now = datetime.datetime.now(datetime.timezone.utc).replace(tzinfo=None, microsecond=0)
    # Accounts made later start from the Data volume's user template (/System/Library/User Template links to it).
    yield f'{TEMPLATE}/Non_localized/{WALLPAPER_INDEX}', wallpaper_index(now), 0o644, 0, 0
    # launchd may already have registered a system job before reading disabled.plist.
    # Apply the same policy once from a regular system-domain job.
    script = 'Library/Scripts/muyu-offline-services.sh'
    label = 'org.muyu.offline-services'
    yield script, (Path(__file__).parent / 'bringup/offline-services.sh').read_bytes(), 0o755, 0, 0
    yield updated('Library/LaunchDaemons/' + label + '.plist', {
        'Label': label, 'RunAtLoad': True,
        'ProgramArguments': ['/bin/sh', '/' + script, *OFFLINE_SERVICES],
        'StandardErrorPath': '/dev/console',
    })
    yield (
        'Library/LaunchDaemons/org.unixnu.spotlight-off.plist',
        (Path(__file__).parent / 'bringup/org.unixnu.spotlight-off.plist').read_bytes(),
        0o644,
        0,
        0,
    )
    if skips_setup(settings):
        yield 'private/var/db/.AppleSetupDone', b'', 0o644, 0, 0
        languages, locale, templates = localization(settings)
        yield updated(GLOBAL, {'AppleLanguages': languages, 'AppleLocale': locale})
        zone = settings.get('time_zone', TIME_ZONES.get(locale.rsplit('_', 1)[-1]))
        if zone:
            if not re.fullmatch(r'[A-Za-z_]+(?:/[A-Za-z0-9_+-]+)*', zone):
                raise ValueError(f'invalid time zone {zone!r}')
            yield 'private/etc/localtime', ('/var/db/timezone/zoneinfo/' + zone).encode(), SYMLINK, 0, 0
        board = tomllib.loads((Path(__file__).resolve().parents[1] / 'boards/muyu/board.toml').read_text())
        yield updated('Library/Preferences/com.apple.keyboardtype.plist',
                      {'keyboardtype': dict(board['desktop']['keyboard_types'])})
        yield updated(SETUP, {'SkipSetupItems': SKIP_PANES})
    # macOS updates need Apple's personalised boot, which this hardware cannot take: no automatic check,
    # download or install of them. Security data files (XProtect, configuration data) stay on.
    yield updated('Library/Preferences/com.apple.SoftwareUpdate.plist', {
        'AutomaticCheckEnabled': False, 'AutomaticDownload': False, 'AutomaticallyInstallMacOSUpdates': False,
        'ConfigDataInstall': True, 'CriticalUpdateInstall': True})
    name = settings.get('user')
    if not name:
        if settings.get('auto_login') or settings.get('accessibility_keyboard'):
            raise ValueError('desktop options require a user')
        return
    if not re.fullmatch(r'[a-z][a-z0-9_]{0,30}', name):
        raise ValueError('invalid local account name')
    password = settings['password'].encode()
    if b'\0' in password:
        raise ValueError('password must not contain NUL')
    uid = 501
    accounts = [plistlib.loads(data) for path, data in originals.items() if path.startswith(USERS + '/')]
    if any(name in a.get('name', []) or str(uid) in a.get('uid', []) for a in accounts):
        raise ValueError('user name or UID already present in Data template')
    home = 'Users/' + name
    salt = os.urandom(32)
    rounds = 100000
    verifier = hashlib.pbkdf2_hmac('sha512', password, salt, rounds, 128)
    shadow = plistlib.dumps({'SALTED-SHA512-PBKDF2': dict(entropy=verifier, iterations=rounds, salt=salt)},
                            fmt=plistlib.FMT_BINARY)
    # Omit ;DisabledTags;SecureToken now that boards/muyu/board.toml sets no-effaceable-storage = 1,
    # letting apfs.kext use its dummy keybag so software SecureToken / LocalAuthentication work cleanly.
    auth = [] if not password else [';ShadowHash;HASHLIST:<SALTED-SHA512-PBKDF2>']
    record = dict(name=[name], realname=[name], uid=[str(uid)], gid=['20'], home=['/' + home],
                  shell=['/bin/zsh'], generateduid=[str(uuid.uuid4()).upper()], passwd=['********'],
                  authentication_authority=auth)
    if password:
        record['ShadowHashData'] = [shadow]
    yield updated(f'{USERS}/{name}.plist', record, 0o600)
    # The account's own overrides, as `launchctl disable gui/501/...` records them.
    if USER_DISABLED:
        user_disabled = plistlib.dumps(dict.fromkeys(USER_DISABLED, True), fmt=plistlib.FMT_BINARY)
        yield f'{DISABLED_DIR}/disabled.{uid}.plist', user_disabled, 0o644, 0, 0
    yield f'{home}/{WALLPAPER_INDEX}', wallpaper_index(now), 0o600, uid, 20
    # The only account is an administrator, as the first account Setup Assistant creates on a Mac;
    # without it nobody can approve installs or locked System Settings panes.
    for group in (STAFF, ADMIN):
        if group in originals:
            members = plistlib.loads(originals[group])
            for key, member in (('users', name), ('groupmembers', record['generateduid'][0])):
                if member not in members.setdefault(key, []):
                    members[key].append(member)
            yield updated(group, members, 0o600)
    if skips_setup(settings):
        yield home + '/.skipbuddy', b'', 0o600, uid, 20
        languages, locale, templates = localization(settings)
        # The home starts from the first localized template present (data-template.sh): keep its values.
        copied = next((originals[p] for p in (f'{TEMPLATE}/{t}/{GLOBAL}' for t in templates + ['English.lproj'])
                       if p in originals), None)
        values = plistlib.loads(copied) if copied else {}
        values.update(AppleLanguages=languages, AppleLocale=locale)
        yield f'{home}/{GLOBAL}', plistlib.dumps(values, fmt=plistlib.FMT_BINARY), 0o600, uid, 20
        sources = input_sources(settings.get('language', LANGUAGE))
        if sources:
            yield f'{home}/{HITOOLBOX}', plistlib.dumps(sources, fmt=plistlib.FMT_BINARY), 0o600, uid, 20
    # Screen saver and lock delay stay macOS's defaults; wallpaper is seeded as the static picture Mac Blue above.
    yield from keybag_grace()
    login = {}
    if settings.get('auto_login'):
        login['autoLoginUser'] = name
        # FileVault auto-login otherwise lands on the lock screen; with the dummy keybag
        # (no Secure Enclave) loginwindow can also decide to lock right after login.
        login['autoLoginUserScreenLocked'] = False
        yield 'private/var/db/muyu-build-utc', now.strftime('%m%d%H%M%Y.%S\n').encode(), 0o644, 0, 0
        key = bytes.fromhex('7d895223d2bcddeaa3b91f')
        padded = password + b'\0'
        padded += bytes(-len(padded) % 12)
        encoded = bytes(b ^ key[i % len(key)] for i, b in enumerate(padded))
        yield 'private/etc/kcpassword', encoded, 0o600, 0, 0
    if settings.get('disable_lock'):
        # The tablet has no keybag: the stock screen saver / display sleep would lock immediately
        # and the seeded user cannot type a password on the lock screen without a virtual keyboard.
        login['DisableScreenLockImmediate'] = True
        saver = {'askForPassword': False, 'askForPasswordDelay': 0, 'idleTime': 0}
        yield 'Library/Preferences/com.apple.screensaver.plist', plistlib.dumps(saver), 0o644, 0, 0
        yield f'{home}/Library/Preferences/com.apple.screensaver.plist', plistlib.dumps(saver), 0o600, uid, 20
    if settings.get('keep_awake'):
        yield 'Library/LaunchDaemons/org.muyu.keep-awake.plist', plistlib.dumps({
            'Label': 'org.muyu.keep-awake', 'RunAtLoad': True, 'KeepAlive': True,
            'ProgramArguments': ['/usr/bin/caffeinate', '-d', '-i', '-s'],
        }), 0o644, 0, 0
    if settings.get('accessibility_keyboard'):
        # virtualKeyboardOnOff only makes universalaccessd start Assistive Control; the panel it shows comes from
        # AssistiveControlType, which the System Settings switch writes as 2 (the keyboard). The login window reads
        # the same keys from loginwindow's accessibilitySettings (Lock Screen > Accessibility Options), so the
        # keyboard is there after a logout too.
        keyboard = {'virtualKeyboardOnOff': True, 'AssistiveControlType': 2}
        login['accessibilitySettings'] = keyboard
        yield updated(home + '/Library/Preferences/com.apple.universalaccess.plist',
                      {**keyboard, 'virtualKeyboardEnabledByAccessibility': True}, uid=uid, gid=20)
    if login:
        yield updated(LOGIN, login)
