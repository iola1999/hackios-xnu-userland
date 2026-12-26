/*
 * control_app_client.h - Objective-C IPC client for annibale-settingsd and
 * read-only live kernel telemetry queries for AnnibaleControl.app.
 */
#ifndef ANNIBALE_CONTROL_APP_CLIENT_H
#define ANNIBALE_CONTROL_APP_CLIENT_H

#import <UIKit/UIKit.h>

#include "annibale_settings_core.h"

NS_ASSUME_NONNULL_BEGIN

@interface AnnibaleTelemetry : NSObject
@property (nonatomic, assign) BOOL batteryPresent;
@property (nonatomic, assign) int32_t socPct;
@property (nonatomic, assign) int32_t voltageMv;
@property (nonatomic, assign) int32_t currentMa;
@property (nonatomic, assign) int32_t tempC;
@property (nonatomic, assign) BOOL chargerPresent;
@property (nonatomic, assign) BOOL charging;
@property (nonatomic, assign) int32_t chargerAction;
@property (nonatomic, assign) int32_t cycles;
@property (nonatomic, assign) int32_t fullUah;
@property (nonatomic, assign) int32_t designUah;
@property (nonatomic, assign) BOOL batteryOnlyValid;
@property (nonatomic, assign) BOOL batteryOnly;
@property (nonatomic, assign) int32_t fbOverlay;
@property (nonatomic, assign) int32_t fbStill;
@property (nonatomic, copy) NSString *chargerStateText;
@property (nonatomic, copy) NSString *backlightCapText;
@property (nonatomic, copy) NSString *activeBootargs;

- (double)netPowerWatts;
- (NSInteger)batteryHealthPercent;
- (NSString *)powerBadgeText;
@end

@interface AnnibaleDiagExportResult : NSObject
@property (nonatomic, assign) BOOL ok;
@property (nonatomic, copy) NSString *path;
@property (nonatomic, assign) NSUInteger bytes;
@property (nonatomic, assign) uint32_t redactedTotal;
@property (nonatomic, assign) uint32_t redactedMac;
@property (nonatomic, assign) uint32_t redactedIp;
@property (nonatomic, assign) uint32_t redactedSecret;
@property (nonatomic, assign) uint32_t redactedPath;
@property (nonatomic, assign) uint32_t redactedTelecom;
@property (nonatomic, assign) BOOL truncated;
@property (nonatomic, copy, nullable) NSString *content;
@property (nonatomic, copy, nullable) NSString *errorMessage;
@end

typedef void (^AnnibaleActionCompletion)(BOOL ok, BOOL appliedNow, BOOL needsReboot, NSString * _Nullable message);
typedef void (^AnnibaleDiagCompletion)(AnnibaleDiagExportResult *result);

@interface AnnibaleSettingsClient : NSObject

@property (nonatomic, readonly) BOOL daemonConnected;
@property (nonatomic, readonly, copy) NSString *stagedBootargs;
@property (nonatomic, readonly, copy, nullable) NSString *lastError;

+ (instancetype)sharedClient;

- (struct ann_settings_state)currentState;
- (int32_t)valueForID:(enum ann_setting_id)settingID;
- (struct ann_island_rect)currentIsland;
- (struct ann_fod_config)currentFOD;
- (BOOL)hasPendingRebootBootargs:(NSString *)activeBootargs;

- (AnnibaleTelemetry *)readLiveTelemetry;

- (void)refreshAllWithCompletion:(nullable void (^)(BOOL connected))completion;
- (void)setSettingID:(enum ann_setting_id)settingID
               value:(int32_t)value
          completion:(nullable AnnibaleActionCompletion)completion;
- (void)setIsland:(struct ann_island_rect)rect
       completion:(nullable AnnibaleActionCompletion)completion;
- (void)setFOD:(struct ann_fod_config)cfg
    completion:(nullable AnnibaleActionCompletion)completion;
- (void)resetGroup:(enum ann_setting_group)group
        completion:(nullable AnnibaleActionCompletion)completion;
- (void)resetAllWithCompletion:(nullable AnnibaleActionCompletion)completion;
- (void)exportDiagnosticWithCompletion:(nullable AnnibaleDiagCompletion)completion;

@end

/* View controllers implemented in control_app_{fod,island,diag}_vc.m. */
@interface AnnibaleFODViewController : UITableViewController
@end

@interface AnnibaleIslandViewController : UITableViewController
@end

@interface AnnibaleDiagViewController : UIViewController
@end

NS_ASSUME_NONNULL_END

#endif /* ANNIBALE_CONTROL_APP_CLIENT_H */
