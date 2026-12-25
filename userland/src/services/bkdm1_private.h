/*
 * bkdm1_private.h - Private BiometricSupport / BiometricKit Objective-C declarations
 * and packed SEP wire structs for /usr/lib/libBKDM1.dylib (Mesa Touch ID plugin).
 */

#ifndef _BKDM1_PRIVATE_H_
#define _BKDM1_PRIVATE_H_

#import <Foundation/Foundation.h>
#include <dispatch/dispatch.h>
#include <os/log.h>
#include <stdint.h>

/* BiometricKit statusMessage codes verified from 23G90 BiometricKit 0x1cb063524 & 0x1cb08a750. */
enum {
	kBKStatusFingerOn           = 63u,
	kBKStatusFingerOff          = 64u,
	kBKStatusCapturePartial     = 86u,
	kBKStatusEnrollProgressBase = 100u,
};

/* BiometricKit SKS / BioLockout bitflags returned by performGetSKSLockStateCommand:outState:. */
enum {
	kBKLockoutNone              = 0u,
	kBKLockoutBeforeFirstUnlock = 1u,
	kBKLockoutBioLockout        = 4u,
};

/* MiniAppleKeyStore kAKSGetLockState (selector 0x07) output flags. */
enum {
	kAKSSelectorGetLockState    = 0x07u,
	kAKSFlagLocked              = 0x0001u,
	kAKSFlagNoPin               = 0x0002u,
	kAKSFlagBeenUnlocked        = 0x0004u,
	kAKSFlagThreshold           = 0x0008u,
};

extern os_log_t __osLog;
extern os_log_t __osLogTrace;

@interface NSXPCListener (BiometricPrivate)
- (void)_setQueue:(dispatch_queue_t)queue;
@end

@interface BiometricKitIdentity : NSObject <NSSecureCoding, NSCopying>
+ (instancetype)biometricKitIdentity;
@property (nonatomic, strong) NSUUID *uuid;
@property (nonatomic, assign) uint32_t userID;
@property (nonatomic, assign) int type;
@property (nonatomic, assign) int attribute;
@property (nonatomic, assign) int entity;
@property (nonatomic, copy) NSString *name;
@property (nonatomic, strong) NSDate *creationTime;
@property (nonatomic, assign) int64_t matchCount;
@end

@interface BiometricKitXPCExportedClientObject : NSObject
- (void)enrollResult:(BiometricKitIdentity *)identity details:(NSDictionary *)details;
- (void)matchResult:(BiometricKitIdentity *)identity details:(NSDictionary *)details;
@end

@interface BiometricOperation : NSObject
@property (nonatomic, readonly) int type;
@property (nonatomic, strong) BiometricKitXPCExportedClientObject *client;
@end

@interface BiometricEnrollOperation : BiometricOperation
@property (nonatomic, assign) uint32_t userID;
@end

@interface BiometricMatchOperation : BiometricOperation
@property (nonatomic, assign) uint32_t userID;
@property (nonatomic, strong) NSData *selectedIdentitiesBlob;
@property (nonatomic, assign) BOOL forUnlock;
@property (nonatomic, assign) BOOL forCredentialSet;
@property (nonatomic, assign) BOOL stopOnSuccess;
@property (nonatomic, assign) BOOL noBioLockout;
@property (nonatomic, strong) NSData *acmContext;
@end

@interface BiometricPresenceDetectOperation : BiometricOperation
@end

@interface UserProtectedConfig : NSObject
@property (nonatomic, assign) int unlockEnabled;
@property (nonatomic, assign) int identificationEnabled;
@property (nonatomic, assign) int loginEnabled;
@property (nonatomic, assign) int applePayEnabled;
@property (nonatomic, assign) int attentionDetectionEnabled;
@property (nonatomic, assign) int periocularMatchEnabled;
@end

@interface SystemProtectedConfig : NSObject
@property (nonatomic, assign) int biometryEnabled;
@property (nonatomic, assign) int unlockEnabled;
@property (nonatomic, assign) int identificationEnabled;
@property (nonatomic, assign) int loginEnabled;
@property (nonatomic, assign) int unlockTokenMaxLifetime;
@property (nonatomic, assign) int bioMatchLifespan;
@property (nonatomic, assign) int passcodeInputLifespan;
@property (nonatomic, assign) int periocularMatchEnabled;
@end

@interface BKCatacomb : NSObject
@property (nonatomic, readonly) NSString *catacombDir;
@end

@interface CatacombComponent : NSObject
@property (nonatomic, readonly) uint32_t userID;
@end

@interface BiometricKitXPCServer : NSObject <NSXPCListenerDelegate>
- (dispatch_queue_t)cmdDispatchQueue;
- (BKCatacomb *)catacomb;
- (NSArray *)identitiesOfUser:(uint32_t)uid;
- (uint64_t)identitiesCount;
- (BiometricKitIdentity *)getIdentityObjectByUserID:(uint32_t)uid UUID:(NSUUID *)uuid;
- (void)addIdentityObject:(BiometricKitIdentity *)identity;
- (int)updatePropertiesOfIdentities;
- (int)saveCatacomb;
- (void)setTemplatesAtBoot:(BOOL)val;
- (void)setCatacombFileAccessed:(BOOL)val;
- (void)sendStatusMessage:(uint32_t)msg toClient:(BiometricKitXPCExportedClientObject *)client;
- (void)switchToNextBioOperation:(BOOL)stopCurrent;
- (void)updateEnrollmentChangedNotification:(BOOL)enrolled;
- (void)postGeneralLockoutStateNotification;
@end

struct bkdm1_sep_ident {
	uint32_t uid;
	uint8_t  uuid[16];
} __attribute__((packed));

struct bkdm1_catacomb_state {
	uint32_t uid;
	uint32_t state;
} __attribute__((packed));

struct bkdm1_last_match_event {
	uint64_t time_ms;
	uint8_t  result;
	uint8_t  pad[3];
	struct bkdm1_sep_ident ident;
} __attribute__((packed));

struct bkdm1_daemon_info {
	uint32_t version;
	uint32_t status;
	uint32_t max_templates;
	uint64_t sensor_id;
	uint8_t  flags[3];
} __attribute__((packed));

#endif /* _BKDM1_PRIVATE_H_ */
