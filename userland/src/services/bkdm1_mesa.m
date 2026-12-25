/*
 * bkdm1_mesa.m - Touch ID (Mesa) biometrickitd plugin (/usr/lib/libBKDM1.dylib)
 * for REDMI K90 (annibale, SM8750, QFS4008 ultrasonic sensor).
 *
 * Loaded by Apple's signed /usr/libexec/biometrickitd -module 1 via dlopen().
 * Subclasses BiometricSupport's BiometricKitXPCServer and drives /dev/annibale-fp.
 */

#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#include <CommonCrypto/CommonDigest.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <notify.h>
#include <objc/message.h>
#include <os/log.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "annibale_fp.h"
#include "bkdm1_alignment.h"
#include "bkdm1_private.h"

#define BKDM1_FP_DIR                "/private/var/annibale/fingerprint"
#define BKDM1_PROTECTED_CFG_PLIST   "/private/var/annibale/fingerprint/protected_config.plist"

static uint32_t
bkdm1_query_aks_flags(bool *out_ok)
{
	if (out_ok != NULL) {
		*out_ok = false;
	}
	io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault,
	    IOServiceMatching("AppleKeyStore"));
	if (svc == IO_OBJECT_NULL) {
		return 0;
	}
	io_connect_t conn = IO_OBJECT_NULL;
	kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
	IOObjectRelease(svc);
	if (kr != KERN_SUCCESS || conn == IO_OBJECT_NULL) {
		return 0;
	}
	uint64_t in_scalar = 0;
	uint64_t out_scalar = 0;
	uint32_t out_cnt = 1;
	kr = IOConnectCallScalarMethod(conn, kAKSSelectorGetLockState,
	    &in_scalar, 1, &out_scalar, &out_cnt);
	IOServiceClose(conn);
	if (kr != KERN_SUCCESS || out_cnt < 1) {
		return 0;
	}
	if (out_ok != NULL) {
		*out_ok = true;
	}
	return (uint32_t)out_scalar;
}

static bool
bkdm1_selected_blob_allows(NSData *blob, uint32_t uid, const uint8_t uuid[16])
{
	if (blob == nil || blob.length < sizeof(struct bkdm1_sep_ident)) {
		return true;
	}
	const uint8_t *bytes = (const uint8_t *)blob.bytes;
	size_t count = blob.length / sizeof(struct bkdm1_sep_ident);
	for (size_t i = 0; i < count; i++) {
		struct bkdm1_sep_ident rec;
		memcpy(&rec, bytes + i * sizeof(rec), sizeof(rec));
		if ((rec.uid == uid || rec.uid == 0xffffffffu) &&
		    memcmp(rec.uuid, uuid, 16) == 0) {
			return true;
		}
	}
	return false;
}

@interface BiometricKitXPCServerMesa : BiometricKitXPCServer {
	int _devFd;
	dispatch_queue_t _hwQueue;
	pthread_mutex_t _alignLock;
	uint8_t _alignBuf[BKDM1_ALIGNMENT_BYTES];
	_Atomic uint64_t _activeSeq;
	uint32_t _bioFailCount;
	BOOL _bioLockedOut;
	int _lockNotifyToken;
	int _passcodeNotifyToken;
	int _userUnlockEnabled;
	int _userIdentEnabled;
	int _userLoginEnabled;
	int _userApplePayEnabled;
	int _sysBiometryEnabled;
	int _sysUnlockEnabled;
	int _sysIdentEnabled;
	int _sysLoginEnabled;
	int _sysUnlockLifetime;
	NSUUID *_catacombUUID;
	struct bkdm1_last_match_event _lastMatch;
}
- (instancetype)initWithDeviceFD:(int)fd;
- (void)shutdown;
@end

@implementation BiometricKitXPCServerMesa

- (void)loadPersistedConfig
{
	_userUnlockEnabled = 1;
	_userIdentEnabled = 1;
	_userLoginEnabled = 1;
	_userApplePayEnabled = 1;
	_sysBiometryEnabled = 1;
	_sysUnlockEnabled = 1;
	_sysIdentEnabled = 1;
	_sysLoginEnabled = 1;
	_sysUnlockLifetime = 30;
	_catacombUUID = [NSUUID UUID];

	NSDictionary *dict = [NSDictionary dictionaryWithContentsOfFile:@BKDM1_PROTECTED_CFG_PLIST];
	if (![dict isKindOfClass:[NSDictionary class]]) {
		return;
	}
	NSNumber *v;
	if ((v = dict[@"userUnlock"]) != nil) _userUnlockEnabled = v.intValue;
	if ((v = dict[@"userIdent"]) != nil) _userIdentEnabled = v.intValue;
	if ((v = dict[@"userLogin"]) != nil) _userLoginEnabled = v.intValue;
	if ((v = dict[@"userPay"]) != nil) _userApplePayEnabled = v.intValue;
	if ((v = dict[@"sysBio"]) != nil) _sysBiometryEnabled = v.intValue;
	if ((v = dict[@"sysUnlock"]) != nil) _sysUnlockEnabled = v.intValue;
	if ((v = dict[@"sysIdent"]) != nil) _sysIdentEnabled = v.intValue;
	if ((v = dict[@"sysLogin"]) != nil) _sysLoginEnabled = v.intValue;
	if ((v = dict[@"sysLifetime"]) != nil) _sysUnlockLifetime = v.intValue;
	NSString *uuidStr = dict[@"catacombUUID"];
	if ([uuidStr isKindOfClass:[NSString class]]) {
		NSUUID *u = [[NSUUID alloc] initWithUUIDString:uuidStr];
		if (u != nil) {
			_catacombUUID = u;
		}
	}
}

- (void)savePersistedConfig
{
	NSDictionary *dict = @{
		@"userUnlock": @(_userUnlockEnabled),
		@"userIdent": @(_userIdentEnabled),
		@"userLogin": @(_userLoginEnabled),
		@"userPay": @(_userApplePayEnabled),
		@"sysBio": @(_sysBiometryEnabled),
		@"sysUnlock": @(_sysUnlockEnabled),
		@"sysIdent": @(_sysIdentEnabled),
		@"sysLogin": @(_sysLoginEnabled),
		@"sysLifetime": @(_sysUnlockLifetime),
		@"catacombUUID": _catacombUUID.UUIDString ?: @"",
	};
	[dict writeToFile:@BKDM1_PROTECTED_CFG_PLIST atomically:YES];
	chmod(BKDM1_PROTECTED_CFG_PLIST, 0600);
}

- (void)syncIdentitiesFromKernel
{
	struct annibale_fp_list list;
	memset(&list, 0, sizeof(list));
	if (ioctl(_devFd, ANNIBALE_FP_IOC_LIST, &list) != 0) {
		return;
	}
	BOOL addedAny = NO;
	for (uint32_t i = 0; i < list.count && i < ANNIBALE_FP_MAX_IDENTITIES; i++) {
		const struct annibale_fp_identity_rec *rec = &list.items[i];
		NSUUID *u = [[NSUUID alloc] initWithUUIDBytes:rec->uuid];
		if (u == nil) {
			continue;
		}
		BiometricKitIdentity *existing = [self getIdentityObjectByUserID:rec->uid UUID:u];
		if (existing != nil) {
			continue;
		}
		BiometricKitIdentity *ident = [BiometricKitIdentity biometricKitIdentity];
		if (ident == nil) {
			ident = [[BiometricKitIdentity alloc] init];
		}
		ident.uuid = u;
		ident.userID = rec->uid;
		ident.type = 1;
		ident.attribute = 0;
		ident.entity = (int)rec->slot_id;
		NSString *nm = rec->name[0] ? [NSString stringWithUTF8String:rec->name] : nil;
		if (nm.length == 0) {
			nm = [NSString stringWithFormat:@"Finger %u", rec->slot_id];
		}
		ident.name = nm;
		ident.creationTime = [NSDate date];
		[self addIdentityObject:ident];
		addedAny = YES;
	}
	if (list.count > 0 || [self identitiesCount] > 0) {
		[self setTemplatesAtBoot:YES];
	}
	if (addedAny) {
		[self updatePropertiesOfIdentities];
		[self saveCatacomb];
	}
	[self setCatacombFileAccessed:YES];
}

- (void)registerKeybagNotifications
{
	_lockNotifyToken = -1;
	_passcodeNotifyToken = -1;
	dispatch_queue_t q = [self cmdDispatchQueue] ?: dispatch_get_main_queue();
	__unsafe_unretained BiometricKitXPCServerMesa *weakSelf = self;

	notify_register_dispatch("com.apple.mobile.keybagd.lock_status", &_lockNotifyToken, q, ^(int tok) {
		(void)tok;
		bool ok = false;
		uint32_t flags = bkdm1_query_aks_flags(&ok);
		if (ok && (flags & kAKSFlagLocked) == 0) {
			weakSelf->_bioFailCount = 0;
			if (weakSelf->_bioLockedOut) {
				weakSelf->_bioLockedOut = NO;
				[weakSelf postGeneralLockoutStateNotification];
			}
		}
	});
	notify_register_dispatch("com.apple.managedconfiguration.passcodechanged", &_passcodeNotifyToken, q, ^(int tok) {
		(void)tok;
		weakSelf->_bioFailCount = 0;
		weakSelf->_bioLockedOut = NO;
		(void)ioctl(weakSelf->_devFd, ANNIBALE_FP_IOC_DROP_UNLOCK);
		[weakSelf postGeneralLockoutStateNotification];
	});
}

- (instancetype)initWithDeviceFD:(int)fd
{
	_devFd = fd;
	pthread_mutex_init(&_alignLock, NULL);
	bkdm1_build_alignment_packet(_alignBuf, 0, false);
	atomic_store(&_activeSeq, 0);
	_hwQueue = dispatch_queue_create("com.annibale.bkdm1.hw", DISPATCH_QUEUE_SERIAL);
	[self loadPersistedConfig];

	self = [super init];
	if (self != nil) {
		[self syncIdentitiesFromKernel];
		[self registerKeybagNotifications];
	}
	return self;
}

- (void)shutdown
{
	atomic_fetch_add(&_activeSeq, 1);
	if (_lockNotifyToken != -1) {
		notify_cancel(_lockNotifyToken);
		_lockNotifyToken = -1;
	}
	if (_passcodeNotifyToken != -1) {
		notify_cancel(_passcodeNotifyToken);
		_passcodeNotifyToken = -1;
	}
	if (_devFd >= 0) {
		(void)ioctl(_devFd, ANNIBALE_FP_IOC_CANCEL);
		close(_devFd);
		_devFd = -1;
	}
}

- (BOOL)getEnabledForUnlock
{
	bool ok = false;
	uint32_t flags = bkdm1_query_aks_flags(&ok);
	if (ok && (flags & kAKSFlagNoPin) != 0) {
		return NO;
	}
	return (_userUnlockEnabled != 0 && _sysUnlockEnabled != 0 && _sysBiometryEnabled != 0);
}

- (int)performGetDeviceHardwareStateCommand:(uint32_t *)outState
{
	if (outState != NULL) {
		*outState = 2u; /* 2 = healthy sensor hardware (verified against libBKDM2 0x2a222cb60) */
	}
	return 0;
}

- (int)performGetSKSLockStateCommand:(uint32_t)uid outState:(uint32_t *)outState
{
	(void)uid;
	uint32_t state = kBKLockoutNone;
	bool ok = false;
	uint32_t flags = bkdm1_query_aks_flags(&ok);
	if (ok) {
		if ((flags & kAKSFlagLocked) == 0) {
			_bioFailCount = 0;
			_bioLockedOut = NO;
		}
		if ((flags & kAKSFlagNoPin) == 0 && (flags & kAKSFlagBeenUnlocked) == 0) {
			state |= kBKLockoutBeforeFirstUnlock;
		}
		if ((flags & kAKSFlagThreshold) != 0) {
			state |= kBKLockoutBioLockout;
		}
	}
	if (_bioLockedOut) {
		state |= kBKLockoutBioLockout;
	}
	if (outState != NULL) {
		*outState = state;
	}
	return 0;
}

- (int)performRequestMaxIdentityCountCommand:(uint32_t *)outCount
{
	if (outCount != NULL) {
		*outCount = ANNIBALE_FP_MAX_IDENTITIES;
	}
	return 0;
}

- (int)performGetFreeIdentityCountCommand:(uint32_t)uid outCount:(uint32_t *)outCount
{
	struct annibale_fp_list list;
	memset(&list, 0, sizeof(list));
	uint32_t used = 0;
	if (ioctl(_devFd, ANNIBALE_FP_IOC_LIST, &list) == 0) {
		for (uint32_t i = 0; i < list.count && i < ANNIBALE_FP_MAX_IDENTITIES; i++) {
			if (uid == 0xffffffffu || list.items[i].uid == uid) {
				used++;
			}
		}
	} else {
		used = (uint32_t)[[self identitiesOfUser:uid] count];
	}
	if (outCount != NULL) {
		*outCount = used < ANNIBALE_FP_MAX_IDENTITIES ? (ANNIBALE_FP_MAX_IDENTITIES - used) : 0u;
	}
	return 0;
}

- (int)performGetFreeIdentityCountCommand:(uint32_t)uid group:(const void *)group outCount:(uint32_t *)outCount
{
	(void)group;
	return [self performGetFreeIdentityCountCommand:uid outCount:outCount];
}

- (int)performGetTemplatesValidityCommand:(uint32_t)uid isValid:(BOOL *)outValid
{
	(void)uid;
	if (outValid != NULL) {
		*outValid = YES;
	}
	return 0;
}

- (int)performIsXARTAvailableCommand:(BOOL *)outAvail
{
	if (outAvail != NULL) {
		*outAvail = NO;
	}
	return 0;
}

- (int)performGetBiometrickitdInfoCommand:(struct bkdm1_daemon_info *)info
{
	if (info != NULL) {
		memset(info, 0, sizeof(*info));
		info->version = ANNIBALE_FP_ABI_VERSION;
		info->status = 0;
		info->max_templates = ANNIBALE_FP_MAX_IDENTITIES;
		struct annibale_fp_status st;
		if (ioctl(_devFd, ANNIBALE_FP_IOC_GET_STATUS, &st) == 0) {
			info->sensor_id = st.chip_id;
		}
	}
	return 0;
}

- (int)performGetIdentitiesListCommand:(uint32_t)uid outBuffer:(NSMutableData *)buf
{
	if (buf == nil) {
		return EINVAL;
	}
	[buf setLength:0];
	struct annibale_fp_list list;
	memset(&list, 0, sizeof(list));
	if (ioctl(_devFd, ANNIBALE_FP_IOC_LIST, &list) != 0) {
		return errno ? errno : EIO;
	}
	for (uint32_t i = 0; i < list.count && i < ANNIBALE_FP_MAX_IDENTITIES; i++) {
		if (uid != 0xffffffffu && list.items[i].uid != uid) {
			continue;
		}
		struct bkdm1_sep_ident rec;
		rec.uid = list.items[i].uid;
		memcpy(rec.uuid, list.items[i].uuid, 16);
		[buf appendBytes:&rec length:sizeof(rec)];
	}
	return 0;
}

- (int)performGetIdentityRecordsCommand:(NSMutableData *)buf
{
	return [self performGetIdentitiesListCommand:0xffffffffu outBuffer:buf];
}

- (int)performGetBioDeviceListCommand:(NSMutableData *)buf
{
	if (buf != nil) {
		[buf setLength:0];
	}
	return 0;
}

- (int)performRemoveIdentityCommand:(const struct bkdm1_sep_ident *)ident
{
	if (ident == NULL) {
		return EINVAL;
	}
	struct annibale_fp_delete_req req;
	memset(&req, 0, sizeof(req));
	req.mode = ANNIBALE_FP_DELETE_BY_UUID;
	req.uid = ident->uid;
	memcpy(req.uuid, ident->uuid, 16);
	if (ioctl(_devFd, ANNIBALE_FP_IOC_DELETE, &req) != 0 && errno != ENOENT) {
		return errno ? errno : EIO;
	}
	return 0;
}

- (int)performRemoveUserDataCommand:(uint32_t)uid
{
	struct annibale_fp_delete_req req;
	memset(&req, 0, sizeof(req));
	req.mode = ANNIBALE_FP_DELETE_ALL_UID;
	req.uid = uid;
	if (ioctl(_devFd, ANNIBALE_FP_IOC_DELETE, &req) != 0) {
		return errno ? errno : EIO;
	}
	return 0;
}

- (int)performDropUnlockTokenCommand
{
	(void)ioctl(_devFd, ANNIBALE_FP_IOC_DROP_UNLOCK);
	return 0;
}

- (int)performDisplayStatusChangedCommand:(BOOL)on
{
	uint32_t val = on ? 1u : 0u;
	(void)ioctl(_devFd, ANNIBALE_FP_IOC_DISPLAY_STATE, &val);
	return 0;
}

- (int)performForceBioLockoutCommand:(uint32_t)uid
{
	(void)uid;
	_bioLockedOut = YES;
	(void)ioctl(_devFd, ANNIBALE_FP_IOC_DROP_UNLOCK);
	return 0;
}

- (int)performSaveBioLockoutRecordCommand:(NSMutableData *)buf
{
	if (buf != nil) {
		[buf setLength:0];
	}
	return 0;
}

- (int)performLoadBioLockoutRecordCommand:(NSData *)data
{
	(void)data;
	return 0;
}

- (int)performGetLastMatchEventCommand:(struct bkdm1_last_match_event *)outEvent
{
	if (outEvent != NULL) {
		memcpy(outEvent, &_lastMatch, sizeof(*outEvent));
	}
	return 0;
}

/* Catacomb metadata hooks: allow BiometricKitXPCServer to load existing .cat files if present. */
- (int)performGetCatacombStateCommand:(NSMutableData *)buf
{
	if (buf == nil) {
		return EINVAL;
	}
	[buf setLength:0];
	NSString *dir = [[self catacomb] catacombDir];
	if (dir.length > 0) {
		NSArray<NSString *> *files = [[NSFileManager defaultManager] contentsOfDirectoryAtPath:dir error:nil];
		BOOL has501 = NO;
		for (NSString *f in files) {
			if ([f hasSuffix:@".cat"] && [f containsString:@"501"]) {
				has501 = YES;
				break;
			}
		}
		if (has501) {
			struct bkdm1_catacomb_state st = { .uid = 501u, .state = 1u };
			[buf appendBytes:&st length:sizeof(st)];
		}
	}
	return 0;
}

- (int)performGetCatacombGroupStateCommand:(NSMutableData *)buf
{
	if (buf != nil) {
		[buf setLength:0];
	}
	return 0;
}

- (int)performPrepareSaveCatacombCommand:(CatacombComponent *)comp outDataSize:(uint32_t *)outSize
{
	(void)comp;
	if (outSize != NULL) {
		*outSize = 16u;
	}
	return 0;
}

- (int)performCompleteSaveCatacombCommand:(CatacombComponent *)comp outBuffer:(NSMutableData *)buf
{
	(void)comp;
	if (buf != nil) {
		uint8_t uuidBytes[16];
		[_catacombUUID getUUIDBytes:uuidBytes];
		[buf setLength:0];
		[buf appendBytes:uuidBytes length:sizeof(uuidBytes)];
	}
	return 0;
}

- (int)performConfirmSaveCatacombCommand:(CatacombComponent *)comp
{
	(void)comp;
	return 0;
}

- (int)performNoCatacombCommand:(uint32_t)uid
{
	(void)uid;
	return 0;
}

- (int)performLoadCatacombCommand:(CatacombComponent *)comp inData:(NSData *)data
{
	(void)comp;
	if (data != nil && data.length == 16) {
		NSUUID *u = [[NSUUID alloc] initWithUUIDBytes:data.bytes];
		if (u != nil) {
			_catacombUUID = u;
		}
	}
	return 0;
}

- (int)performGetCatacombUUIDCommand:(uint32_t)uid outUUID:(NSUUID **)outUUID
{
	(void)uid;
	if (outUUID != NULL) {
		*outUUID = _catacombUUID;
	}
	return 0;
}

- (int)performGetCatacombHashCommand:(uint32_t)uid outHash:(NSData **)outHash
{
	NSMutableData *identBuf = [NSMutableData data];
	[self performGetIdentitiesListCommand:uid outBuffer:identBuf];
	uint8_t digest[CC_SHA256_DIGEST_LENGTH];
	CC_SHA256(identBuf.bytes, (CC_LONG)identBuf.length, digest);
	if (outHash != NULL) {
		*outHash = [NSData dataWithBytes:digest length:sizeof(digest)];
	}
	return 0;
}

- (int)performGetProtectedConfigCommand:(uint32_t)uid
                              outSetCfg:(UserProtectedConfig **)outSet
                        outEffectiveCfg:(UserProtectedConfig **)outEff
{
	(void)uid;
	UserProtectedConfig *setCfg = [[UserProtectedConfig alloc] init];
	setCfg.unlockEnabled = _userUnlockEnabled;
	setCfg.identificationEnabled = _userIdentEnabled;
	setCfg.loginEnabled = _userLoginEnabled;
	setCfg.applePayEnabled = _userApplePayEnabled;
	setCfg.attentionDetectionEnabled = 0;
	setCfg.periocularMatchEnabled = 0;

	UserProtectedConfig *effCfg = [[UserProtectedConfig alloc] init];
	effCfg.unlockEnabled = (_userUnlockEnabled != 0 && _sysUnlockEnabled != 0 && _sysBiometryEnabled != 0) ? 1 : 0;
	effCfg.identificationEnabled = (_userIdentEnabled != 0 && _sysIdentEnabled != 0 && _sysBiometryEnabled != 0) ? 1 : 0;
	effCfg.loginEnabled = (_userLoginEnabled != 0 && _sysLoginEnabled != 0 && _sysBiometryEnabled != 0) ? 1 : 0;
	effCfg.applePayEnabled = (_userApplePayEnabled != 0 && _sysBiometryEnabled != 0) ? 1 : 0;
	effCfg.attentionDetectionEnabled = 0;
	effCfg.periocularMatchEnabled = 0;

	if (outSet != NULL) *outSet = setCfg;
	if (outEff != NULL) *outEff = effCfg;
	return 0;
}

- (int)performGetSystemProtectedConfigCommand:(SystemProtectedConfig **)outCfg
{
	SystemProtectedConfig *cfg = [[SystemProtectedConfig alloc] init];
	cfg.biometryEnabled = _sysBiometryEnabled;
	cfg.unlockEnabled = _sysUnlockEnabled;
	cfg.identificationEnabled = _sysIdentEnabled;
	cfg.loginEnabled = _sysLoginEnabled;
	cfg.unlockTokenMaxLifetime = _sysUnlockLifetime;
	cfg.bioMatchLifespan = 30;
	cfg.passcodeInputLifespan = 30;
	cfg.periocularMatchEnabled = 0;
	if (outCfg != NULL) {
		*outCfg = cfg;
	}
	return 0;
}

- (int)performSetProtectedConfigCommand:(uint32_t)uid
                                    cfg:(UserProtectedConfig *)cfg
                               authData:(const void *)auth
{
	(void)uid;
	(void)auth;
	if (cfg != nil) {
		if (cfg.unlockEnabled >= 0) _userUnlockEnabled = cfg.unlockEnabled ? 1 : 0;
		if (cfg.identificationEnabled >= 0) _userIdentEnabled = cfg.identificationEnabled ? 1 : 0;
		if (cfg.loginEnabled >= 0) _userLoginEnabled = cfg.loginEnabled ? 1 : 0;
		if (cfg.applePayEnabled >= 0) _userApplePayEnabled = cfg.applePayEnabled ? 1 : 0;
		[self savePersistedConfig];
	}
	return 0;
}

- (int)performSetSystemProtectedConfigCommand:(SystemProtectedConfig *)cfg
                                     authData:(const void *)auth
{
	(void)auth;
	if (cfg != nil) {
		if (cfg.biometryEnabled >= 0) _sysBiometryEnabled = cfg.biometryEnabled ? 1 : 0;
		if (cfg.unlockEnabled >= 0) _sysUnlockEnabled = cfg.unlockEnabled ? 1 : 0;
		if (cfg.identificationEnabled >= 0) _sysIdentEnabled = cfg.identificationEnabled ? 1 : 0;
		if (cfg.loginEnabled >= 0) _sysLoginEnabled = cfg.loginEnabled ? 1 : 0;
		if (cfg.unlockTokenMaxLifetime > 0) _sysUnlockLifetime = cfg.unlockTokenMaxLifetime;
		[self savePersistedConfig];
	}
	return 0;
}

- (NSData *)pullAlignmentData
{
	uint8_t copy[BKDM1_ALIGNMENT_BYTES];
	pthread_mutex_lock(&_alignLock);
	memcpy(copy, _alignBuf, sizeof(copy));
	bkdm1_consume_alignment_new_node(_alignBuf);
	pthread_mutex_unlock(&_alignLock);
	return [NSData dataWithBytes:copy length:sizeof(copy)];
}

- (int)enrollContinue
{
	return 0;
}

- (void)waitForFingerReleaseWithSeq:(uint64_t)seq
{
	for (int i = 0; i < 400; i++) {
		if (atomic_load(&_activeSeq) != seq) {
			return;
		}
		struct annibale_fp_status st;
		if (ioctl(_devFd, ANNIBALE_FP_IOC_GET_STATUS, &st) != 0 ||
		    st.fod_down == 0 || st.panel_on == 0) {
			return;
		}
		usleep(25000);
	}
}

- (NSString *)nextDefaultFingerNameForUser:(uint32_t)uid
{
	NSArray *existing = [self identitiesOfUser:uid];
	for (uint32_t n = 1; n <= ANNIBALE_FP_MAX_IDENTITIES; n++) {
		NSString *cand = [NSString stringWithFormat:@"Finger %u", n];
		BOOL taken = NO;
		for (BiometricKitIdentity *idObj in existing) {
			if ([idObj.name isEqualToString:cand]) {
				taken = YES;
				break;
			}
		}
		if (!taken) {
			return cand;
		}
	}
	return @"Finger";
}

- (int)performEnrollCommand:(BiometricEnrollOperation *)op
{
	if (op == nil) {
		return EINVAL;
	}
	uint64_t seq = atomic_fetch_add(&_activeSeq, 1) + 1;
	(void)ioctl(_devFd, ANNIBALE_FP_IOC_CANCEL);

	uint32_t uid = op.userID;
	NSUUID *uuid = [NSUUID UUID];
	NSString *fingerName = [self nextDefaultFingerNameForUser:uid];

	struct annibale_fp_enroll_begin eb;
	memset(&eb, 0, sizeof(eb));
	eb.uid = uid;
	[uuid getUUIDBytes:eb.uuid];
	strlcpy(eb.name, fingerName.UTF8String ?: "Finger", sizeof(eb.name));
	if (ioctl(_devFd, ANNIBALE_FP_IOC_ENROLL_BEGIN, &eb) != 0) {
		int err = errno ? errno : EIO;
		os_log_error(__osLog, "BKDM1: ENROLL_BEGIN failed errno=%d ta=%d", err, eb.ta_status);
		return err;
	}

	uint32_t slotId = eb.slot_id_out;
	pthread_mutex_lock(&_alignLock);
	bkdm1_build_alignment_packet(_alignBuf, 0, false);
	pthread_mutex_unlock(&_alignLock);

	BiometricKitXPCExportedClientObject *client = op.client;
	dispatch_queue_t cmdQ = [self cmdDispatchQueue] ?: dispatch_get_main_queue();

	dispatch_async(_hwQueue, ^{
		uint32_t completedSteps = 0;
		uint32_t alignNodes = 0;
		uint32_t totalSteps = 16;
		uint32_t consecutivePartials = 0;
		[self waitForFingerReleaseWithSeq:seq];

		while (atomic_load(&_activeSeq) == seq) {
			uint32_t waitMs = 1000u;
			int wrc = ioctl(_devFd, ANNIBALE_FP_IOC_WAIT_FINGER, &waitMs);
			if (atomic_load(&_activeSeq) != seq) {
				break;
			}
			if (wrc != 0) {
				if (errno == ETIMEDOUT || errno == EINTR) {
					continue;
				}
				break;
			}

			dispatch_async(cmdQ, ^{
				if (atomic_load(&_activeSeq) == seq) {
					[self sendStatusMessage:kBKStatusFingerOn toClient:client];
				}
			});

			struct annibale_fp_enroll_step es;
			memset(&es, 0, sizeof(es));
			es.timeout_ms = 2500u;
			es.wait_finger = 0u;
			int src = ioctl(_devFd, ANNIBALE_FP_IOC_ENROLL_STEP, &es);
			if (atomic_load(&_activeSeq) != seq) {
				break;
			}
			if (src != 0) {
				int savedErr = errno;
				if (savedErr == ETIMEDOUT || savedErr == EAGAIN || savedErr == EINTR) {
					[self waitForFingerReleaseWithSeq:seq];
					dispatch_async(cmdQ, ^{
						if (atomic_load(&_activeSeq) == seq) {
							[self sendStatusMessage:kBKStatusFingerOff toClient:client];
						}
					});
					continue;
				}
				os_log_error(__osLog, "BKDM1: ENROLL_STEP failed errno=%d ta=%d", savedErr, es.ta_status);
				dispatch_async(cmdQ, ^{
					if (atomic_load(&_activeSeq) == seq) {
						[self sendStatusMessage:kBKStatusFingerOff toClient:client];
						[client enrollResult:nil details:nil];
						[self switchToNextBioOperation:YES];
					}
				});
				break;
			}

			if (es.total_steps > 0) {
				totalSteps = es.total_steps;
			}
			if (es.ta_status == 0 && (es.capture_code == 1 || es.capture_code == 2 || es.done)) {
				consecutivePartials = 0;
				if (alignNodes < BKDM1_ALIGNMENT_MAX_NODES) {
					alignNodes++;
				}
				completedSteps++;
				if (es.total_steps > 0 && es.steps_remaining <= es.total_steps) {
					uint32_t fromTa = es.total_steps - es.steps_remaining;
					if (fromTa > completedSteps) {
						completedSteps = fromTa;
					}
				}
				bool isDone = (es.done != 0 && es.committed != 0);
				pthread_mutex_lock(&_alignLock);
				bkdm1_build_alignment_packet(_alignBuf, alignNodes, false);
				pthread_mutex_unlock(&_alignLock);

				uint32_t progress = 255u;
				if (!isDone) {
					progress = (completedSteps * 240u) / (totalSteps ? totalSteps : 16u);
					if (progress < 12u) progress = 12u;
					if (progress > 245u) progress = 245u;
				}
				uint32_t msg = kBKStatusEnrollProgressBase + progress;
				dispatch_async(cmdQ, ^{
					if (atomic_load(&_activeSeq) != seq) {
						return;
					}
					[self sendStatusMessage:msg toClient:client];
					if (isDone) {
						[self sendStatusMessage:kBKStatusFingerOff toClient:client];
						BiometricKitIdentity *ident = [BiometricKitIdentity biometricKitIdentity];
						if (ident == nil) {
							ident = [[BiometricKitIdentity alloc] init];
						}
						ident.uuid = uuid;
						ident.userID = uid;
						ident.type = 1;
						ident.attribute = 0;
						ident.entity = (int)slotId;
						ident.name = fingerName;
						ident.creationTime = [NSDate date];
						[self addIdentityObject:ident];
						[self updatePropertiesOfIdentities];
						[self saveCatacomb];
						[self updateEnrollmentChangedNotification:YES];
						[client enrollResult:ident details:nil];
						[self switchToNextBioOperation:YES];
					}
				});
				if (isDone) {
					break;
				}
			} else if (++consecutivePartials >= 5u) {
				consecutivePartials = 0;
				dispatch_async(cmdQ, ^{
					if (atomic_load(&_activeSeq) == seq) {
						[self sendStatusMessage:kBKStatusCapturePartial toClient:client];
					}
				});
			}
			[self waitForFingerReleaseWithSeq:seq];
			dispatch_async(cmdQ, ^{
				if (atomic_load(&_activeSeq) == seq) {
					[self sendStatusMessage:kBKStatusFingerOff toClient:client];
				}
			});
		}
		if (atomic_load(&_activeSeq) == seq) {
			(void)ioctl(_devFd, ANNIBALE_FP_IOC_CANCEL);
		}
	});
	return 0;
}

- (int)performMatchCommand:(BiometricMatchOperation *)op
{
	if (op == nil) {
		return EINVAL;
	}
	uint64_t seq = atomic_fetch_add(&_activeSeq, 1) + 1;
	(void)ioctl(_devFd, ANNIBALE_FP_IOC_CANCEL);

	uint32_t uid = op.userID;
	BOOL forUnlock = op.forUnlock;
	BOOL forCredentialSet = op.forCredentialSet;
	BOOL stopOnSuccess = op.stopOnSuccess || forUnlock || forCredentialSet;
	BOOL noBioLockout = op.noBioLockout;
	NSData *acmData = [op.acmContext copy];
	NSData *selectedBlob = [op.selectedIdentitiesBlob copy];
	BiometricKitXPCExportedClientObject *client = op.client;
	dispatch_queue_t cmdQ = [self cmdDispatchQueue] ?: dispatch_get_main_queue();

	dispatch_async(_hwQueue, ^{
		struct annibale_fp_list list;
		memset(&list, 0, sizeof(list));
		if (ioctl(_devFd, ANNIBALE_FP_IOC_LIST, &list) != 0 || list.count == 0) {
			return;
		}
		/* Pre-warm fingerpr_ann session ahead of finger-down without consuming a touch. */
		struct annibale_fp_match_req warm;
		memset(&warm, 0, sizeof(warm));
		warm.uid = uid;
		warm.wait_finger = 2u;
		(void)ioctl(_devFd, ANNIBALE_FP_IOC_MATCH, &warm);
		if (!forUnlock) {
			[self waitForFingerReleaseWithSeq:seq];
		}

		uint32_t consecutivePartials = 0;
		while (atomic_load(&_activeSeq) == seq) {
			uint32_t waitMs = 1000u;
			int wrc = ioctl(_devFd, ANNIBALE_FP_IOC_WAIT_FINGER, &waitMs);
			if (atomic_load(&_activeSeq) != seq) {
				break;
			}
			if (wrc != 0) {
				if (errno == ETIMEDOUT || errno == EINTR) {
					continue;
				}
				break;
			}

			dispatch_async(cmdQ, ^{
				if (atomic_load(&_activeSeq) == seq) {
					[self sendStatusMessage:kBKStatusFingerOn toClient:client];
				}
			});

			struct annibale_fp_match_req mr;
			memset(&mr, 0, sizeof(mr));
			mr.uid = uid;
			mr.timeout_ms = 2500u;
			mr.wait_finger = 0u;
			mr.for_unlock = (forUnlock && [self getEnabledForUnlock]) ? 1u : 0u;
			mr.for_credential_set = forCredentialSet ? 1u : 0u;
			if (acmData != nil && acmData.length > 0 && acmData.length <= ANNIBALE_FP_MAX_ACM_CTX) {
				mr.acm_context_len = (uint32_t)acmData.length;
				memcpy(mr.acm_context, acmData.bytes, acmData.length);
			}
			int mrc = ioctl(_devFd, ANNIBALE_FP_IOC_MATCH, &mr);
			if (atomic_load(&_activeSeq) != seq) {
				break;
			}
			if (mrc != 0 && (errno == ETIMEDOUT || errno == EAGAIN || errno == EINTR)) {
				[self waitForFingerReleaseWithSeq:seq];
				dispatch_async(cmdQ, ^{
					if (atomic_load(&_activeSeq) == seq) {
						[self sendStatusMessage:kBKStatusFingerOff toClient:client];
					}
				});
				continue;
			}

			BOOL allowed = (mr.match_status == 1) &&
			    bkdm1_selected_blob_allows(selectedBlob, mr.matched.uid, mr.matched.uuid);
			if (mr.match_status == 1 && allowed) {
				consecutivePartials = 0;
				__block BOOL shouldStop = stopOnSuccess;
				dispatch_sync(cmdQ, ^{
					if (atomic_load(&_activeSeq) != seq) {
						shouldStop = YES;
						return;
					}
					if (stopOnSuccess) {
						[self sendStatusMessage:kBKStatusFingerOff toClient:client];
					}
					_bioFailCount = 0;
					NSUUID *u = [[NSUUID alloc] initWithUUIDBytes:mr.matched.uuid];
					BiometricKitIdentity *ident = [self getIdentityObjectByUserID:mr.matched.uid UUID:u];
					if (ident == nil) {
						[self syncIdentitiesFromKernel];
						ident = [self getIdentityObjectByUserID:mr.matched.uid UUID:u];
					}
					if (ident != nil) {
						ident.matchCount += 1;
					}
					_lastMatch.time_ms = (uint64_t)([[NSDate date] timeIntervalSince1970] * 1000.0);
					_lastMatch.result = 1u;
					_lastMatch.ident.uid = mr.matched.uid;
					memcpy(_lastMatch.ident.uuid, mr.matched.uuid, 16);

					uint32_t sks = 0;
					[self performGetSKSLockStateCommand:mr.matched.uid outState:&sks];
					NSDictionary *details = @{
						@"BKMatchDetailLockoutState": @(sks),
						@"BKMatchDetailUnlocked": @(mr.bio_unlock_armed != 0),
						@"BKMatchDetailCredentialAdded": @(mr.acm_granted != 0),
						@"BKMatchDetailResultIgnored": @NO,
					};
					[client matchResult:ident details:details];
					if (stopOnSuccess) {
						[self switchToNextBioOperation:YES];
					}
				});
				if (shouldStop) {
					break;
				}
			} else if (mr.match_status < 0 || (mr.match_status == 1 && !allowed)) {
				consecutivePartials = 0;
				__block BOOL lockedNow = NO;
				dispatch_sync(cmdQ, ^{
					if (atomic_load(&_activeSeq) != seq) {
						lockedNow = YES;
						return;
					}
					if (!noBioLockout) {
						_bioFailCount++;
						if (_bioFailCount >= 5u) {
							_bioLockedOut = YES;
							(void)ioctl(_devFd, ANNIBALE_FP_IOC_DROP_UNLOCK);
							[self postGeneralLockoutStateNotification];
						}
					}
					_lastMatch.time_ms = (uint64_t)([[NSDate date] timeIntervalSince1970] * 1000.0);
					_lastMatch.result = 0u;
					memset(&_lastMatch.ident, 0, sizeof(_lastMatch.ident));

					uint32_t sks = 0;
					[self performGetSKSLockStateCommand:uid outState:&sks];
					lockedNow = (sks & kBKLockoutBioLockout) != 0;
					if (lockedNow) {
						[self sendStatusMessage:kBKStatusFingerOff toClient:client];
					}
					NSDictionary *details = @{
						@"BKMatchDetailLockoutState": @(sks),
						@"BKMatchDetailUnlocked": @NO,
						@"BKMatchDetailCredentialAdded": @NO,
						@"BKMatchDetailResultIgnored": @NO,
					};
					[client matchResult:nil details:details];
					if (lockedNow) {
						[self switchToNextBioOperation:YES];
					}
				});
				if (lockedNow) {
					break;
				}
			} else if (mr.match_status == 0 && ++consecutivePartials >= 5u) {
				consecutivePartials = 0;
				dispatch_async(cmdQ, ^{
					if (atomic_load(&_activeSeq) == seq) {
						[self sendStatusMessage:kBKStatusCapturePartial toClient:client];
					}
				});
			}
			[self waitForFingerReleaseWithSeq:seq];
			dispatch_async(cmdQ, ^{
				if (atomic_load(&_activeSeq) == seq) {
					[self sendStatusMessage:kBKStatusFingerOff toClient:client];
				}
			});
		}
		if (atomic_load(&_activeSeq) == seq) {
			(void)ioctl(_devFd, ANNIBALE_FP_IOC_CANCEL);
		}
	});
	return 0;
}

- (int)performPresenceDetectCommand:(BiometricPresenceDetectOperation *)op
{
	if (op == nil) {
		return EINVAL;
	}
	uint64_t seq = atomic_fetch_add(&_activeSeq, 1) + 1;
	(void)ioctl(_devFd, ANNIBALE_FP_IOC_CANCEL);

	BiometricKitXPCExportedClientObject *client = op.client;
	dispatch_queue_t cmdQ = [self cmdDispatchQueue] ?: dispatch_get_main_queue();

	dispatch_async(_hwQueue, ^{
		while (atomic_load(&_activeSeq) == seq) {
			uint32_t waitMs = 1000u;
			int wrc = ioctl(_devFd, ANNIBALE_FP_IOC_WAIT_FINGER, &waitMs);
			if (atomic_load(&_activeSeq) != seq) {
				break;
			}
			if (wrc == 0) {
				dispatch_async(cmdQ, ^{
					if (atomic_load(&_activeSeq) == seq) {
						[self sendStatusMessage:kBKStatusFingerOn toClient:client];
						[self switchToNextBioOperation:YES];
					}
				});
				break;
			}
			if (errno != ETIMEDOUT && errno != EINTR) {
				break;
			}
		}
	});
	return 0;
}

- (int)performCancelCommand
{
	atomic_fetch_add(&_activeSeq, 1);
	(void)ioctl(_devFd, ANNIBALE_FP_IOC_CANCEL);
	return 0;
}

@end

static NSXPCListener *gMesaListener = nil;
static BiometricKitXPCServerMesa *gMesaServer = nil;
static dispatch_queue_t gMesaListenerQueue = nil;

__attribute__((visibility("default")))
int
BKDMInitialize(void)
{
	@autoreleasepool {
		os_log_t log = os_log_create("com.apple.BiometricKit", "Daemon-Mesa");
		if (log != nil) {
			__osLog = log;
			__osLogTrace = log;
		}
		(void)mkdir("/private/var/annibale", 0755);
		(void)mkdir(BKDM1_FP_DIR, 0700);
		(void)chmod(BKDM1_FP_DIR, 0700);

		int fd = open(ANNIBALE_FP_DEVICE, O_RDWR | O_CLOEXEC);
		if (fd < 0) {
			os_log_info(log ?: OS_LOG_DEFAULT, "BKDM1: %s unavailable (errno=%d), skipping Mesa",
			    ANNIBALE_FP_DEVICE, errno);
			return ENODEV; /* 19: biometrickitd treats ENODEV as absent hardware without aborting */
		}

		NSXPCListener *(*initMach)(id, SEL, NSString *) =
		    (NSXPCListener *(*)(id, SEL, NSString *))objc_msgSend;
		gMesaListener = initMach([NSXPCListener alloc],
		    sel_registerName("initWithMachServiceName:"), @"com.apple.biometrickitd");
		if (gMesaListener == nil) {
			close(fd);
			return EINVAL;
		}
		gMesaServer = [[BiometricKitXPCServerMesa alloc] initWithDeviceFD:fd];
		if (gMesaServer == nil) {
			gMesaListener = nil;
			close(fd);
			return EINVAL;
		}
		gMesaListenerQueue = dispatch_queue_create("com.apple.biometrickitd.xpcListenerQueue",
		    DISPATCH_QUEUE_SERIAL);
		[gMesaListener setDelegate:gMesaServer];
		if ([gMesaListener respondsToSelector:@selector(_setQueue:)] && gMesaListenerQueue != nil) {
			[gMesaListener _setQueue:gMesaListenerQueue];
		}
		[gMesaListener resume];
		os_log_info(log ?: OS_LOG_DEFAULT, "BKDM1: Mesa Touch ID XPC listener active on com.apple.biometrickitd");
		return 0;
	}
}

__attribute__((visibility("default")))
void
BKDMTerminate(void)
{
	@autoreleasepool {
		if (gMesaListener != nil) {
			[gMesaListener invalidate];
			gMesaListener = nil;
		}
		if (gMesaServer != nil) {
			[gMesaServer shutdown];
			gMesaServer = nil;
		}
		gMesaListenerQueue = nil;
	}
}
