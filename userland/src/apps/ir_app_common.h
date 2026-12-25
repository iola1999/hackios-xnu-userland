/*
 * Shared internal interfaces between ir_app.m (home list, catalog picker, storage)
 * and ir_remote_vc.m (per-category remote control view).
 */
#ifndef IR_APP_COMMON_H
#define IR_APP_COMMON_H

#import <UIKit/UIKit.h>

#include "ir_db.h"

NS_ASSUME_NONNULL_BEGIN

@interface IRSavedDevice : NSObject
@property (nonatomic, copy) NSString *uuid;
@property (nonatomic, copy) NSString *brandId;
@property (nonatomic, copy) NSString *name;
@property (nonatomic, assign) NSUInteger presetIndex;
@property (nonatomic, assign) struct ir_ac_state acState;

+ (nullable instancetype)deviceFromDictionary:(NSDictionary *)dict;
+ (instancetype)deviceWithBrand:(const struct ir_brand *)brand name:(NSString *)name presetIndex:(NSUInteger)presetIndex;
- (NSDictionary *)toDictionary;
- (nullable const struct ir_brand *)brand;
- (NSString *)statusSubtitle;
@end

@interface IRDeviceStore : NSObject
@property (nonatomic, readonly) NSArray<IRSavedDevice *> *devices;

+ (instancetype)sharedStore;
- (IRSavedDevice *)addDeviceForBrand:(const struct ir_brand *)brand;
- (void)removeDeviceAtIndex:(NSUInteger)index;
- (void)save;
@end

@interface IRRemoteViewController : UIViewController
- (instancetype)initWithDevice:(IRSavedDevice *)device;
@end

static inline NSString *
IRCategorySymbolName(enum ir_category category)
{
	switch (category) {
	case IR_CAT_TV:  return @"tv";
	case IR_CAT_STB: return @"appletv";
	case IR_CAT_AC:  return @"snowflake";
	case IR_CAT_FAN: return @"wind";
	case IR_CAT_AV:  return @"hifispeaker";
	default:         return @"dot.radiowaves.left.and.right";
	}
}

static inline NSString *
IRACModeTitle(enum ir_ac_mode mode)
{
	switch (mode) {
	case IR_AC_COOL: return @"制冷";
	case IR_AC_HEAT: return @"制热";
	case IR_AC_DRY:  return @"除湿";
	case IR_AC_FAN:  return @"送风";
	case IR_AC_AUTO: return @"自动";
	default:         return @"制冷";
	}
}

static inline NSString *
IRACFanTitle(enum ir_ac_fan fan)
{
	switch (fan) {
	case IR_AC_FAN_AUTO: return @"自动风";
	case IR_AC_FAN_LOW:  return @"低风";
	case IR_AC_FAN_MED:  return @"中风";
	case IR_AC_FAN_HIGH: return @"高风";
	default:             return @"自动风";
	}
}

NS_ASSUME_NONNULL_END

#endif /* IR_APP_COMMON_H */
