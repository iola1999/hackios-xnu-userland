/*
 * AnnibaleRemote: infrared remote control app for REDMI K90 (/dev/annibale-ir).
 * Manages the user's saved devices, categorized device catalog picker, and navigation root.
 */
#import "ir_app_common.h"

static NSString *const kSavedDevicesKey = @"savedDevices";
static NSString *const kLegacyBoxKey = @"box";

@implementation IRSavedDevice

+ (instancetype)deviceWithBrand:(const struct ir_brand *)brand name:(NSString *)name presetIndex:(NSUInteger)presetIndex
{
	IRSavedDevice *dev = [[IRSavedDevice alloc] init];
	struct ir_ac_state ac = {
		.power = NO,
		.mode = IR_AC_COOL,
		.temp_c = 26,
		.fan = IR_AC_FAN_AUTO,
		.swing = NO,
	};

	dev.uuid = NSUUID.UUID.UUIDString;
	dev.brandId = [NSString stringWithUTF8String:brand->id];
	dev.name = name;
	dev.presetIndex = presetIndex < brand->preset_count ? presetIndex : 0;
	dev.acState = ac;
	return dev;
}

+ (nullable instancetype)deviceFromDictionary:(NSDictionary *)dict
{
	NSString *brandId = [dict[@"brandId"] isKindOfClass:[NSString class]] ? dict[@"brandId"] : nil;
	const struct ir_brand *brand = brandId != nil ? ir_brand_by_id(brandId.UTF8String) : NULL;

	if (brand == NULL) {
		return nil;
	}
	IRSavedDevice *dev = [[IRSavedDevice alloc] init];
	NSString *uuid = [dict[@"uuid"] isKindOfClass:[NSString class]] ? dict[@"uuid"] : nil;
	NSString *name = [dict[@"name"] isKindOfClass:[NSString class]] ? dict[@"name"] : nil;
	NSUInteger presetIdx = [dict[@"presetIndex"] isKindOfClass:[NSNumber class]] ?
	    [dict[@"presetIndex"] unsignedIntegerValue] : 0;
	struct ir_ac_state ac = {
		.power = [dict[@"acPower"] isKindOfClass:[NSNumber class]] ? [dict[@"acPower"] boolValue] : NO,
		.mode = IR_AC_COOL,
		.temp_c = 26,
		.fan = IR_AC_FAN_AUTO,
		.swing = [dict[@"acSwing"] isKindOfClass:[NSNumber class]] ? [dict[@"acSwing"] boolValue] : NO,
	};

	if ([dict[@"acMode"] isKindOfClass:[NSNumber class]]) {
		NSInteger m = [dict[@"acMode"] integerValue];
		if (m >= 0 && m < IR_AC_MODES) {
			ac.mode = (enum ir_ac_mode)m;
		}
	}
	if ([dict[@"acTemp"] isKindOfClass:[NSNumber class]]) {
		NSInteger t = [dict[@"acTemp"] integerValue];
		ac.temp_c = (uint8_t)MIN(MAX(t, 16), 30);
	}
	if ([dict[@"acFan"] isKindOfClass:[NSNumber class]]) {
		NSInteger f = [dict[@"acFan"] integerValue];
		if (f >= 0 && f < IR_AC_FANS) {
			ac.fan = (enum ir_ac_fan)f;
		}
	}

	dev.uuid = uuid.length > 0 ? uuid : NSUUID.UUID.UUIDString;
	dev.brandId = brandId;
	dev.name = name.length > 0 ? name : [NSString stringWithUTF8String:brand->title];
	dev.presetIndex = presetIdx < brand->preset_count ? presetIdx : 0;
	dev.acState = ac;
	return dev;
}

- (NSDictionary *)toDictionary
{
	return @{
		@"uuid": self.uuid,
		@"brandId": self.brandId,
		@"name": self.name,
		@"presetIndex": @(self.presetIndex),
		@"acPower": @(self.acState.power),
		@"acMode": @((NSInteger)self.acState.mode),
		@"acTemp": @(self.acState.temp_c),
		@"acFan": @((NSInteger)self.acState.fan),
		@"acSwing": @(self.acState.swing),
	};
}

- (nullable const struct ir_brand *)brand
{
	return ir_brand_by_id(self.brandId.UTF8String);
}

- (NSString *)statusSubtitle
{
	const struct ir_brand *brand = [self brand];

	if (brand == NULL) {
		return @"";
	}
	NSString *cat = [NSString stringWithUTF8String:ir_category_names[brand->category]];

	if (brand->is_ac) {
		const struct ir_ac_preset *acp = ir_ac_preset_for(brand, (unsigned)self.presetIndex);
		if (!self.acState.power) {
			return [NSString stringWithFormat:@"%@ · 已关机", cat];
		}
		if (acp != NULL && acp->proto == IR_AC_COOLIX && self.acState.mode == IR_AC_FAN) {
			return [NSString stringWithFormat:@"%@ · %@", cat, IRACModeTitle(self.acState.mode)];
		}
		return [NSString stringWithFormat:@"%@ · %@ %u°C", cat, IRACModeTitle(self.acState.mode), self.acState.temp_c];
	}
	if (brand->preset_count > 1) {
		const struct ir_preset *preset = ir_preset_for(brand, (unsigned)self.presetIndex);
		if (preset != NULL) {
			NSString *lbl = [NSString stringWithUTF8String:preset->label];
			if (strcmp(brand->id, "cmcc_box") == 0) {
				return [NSString stringWithFormat:@"%@ · 方案 %@", cat, lbl];
			}
			return [NSString stringWithFormat:@"%@ · %@", cat, lbl];
		}
	}
	return cat;
}

@end

@implementation IRDeviceStore {
	NSMutableArray<IRSavedDevice *> *_items;
}

+ (instancetype)sharedStore
{
	static IRDeviceStore *store;
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		store = [[IRDeviceStore alloc] init];
	});
	return store;
}

- (instancetype)init
{
	self = [super init];
	if (self != nil) {
		_items = [NSMutableArray array];
		[self load];
	}
	return self;
}

- (NSArray<IRSavedDevice *> *)devices
{
	return [_items copy];
}

- (void)load
{
	NSUserDefaults *defaults = NSUserDefaults.standardUserDefaults;
	id raw = [defaults objectForKey:kSavedDevicesKey];

	[_items removeAllObjects];
	if ([raw isKindOfClass:[NSArray class]]) {
		for (id entry in (NSArray *)raw) {
			if ([entry isKindOfClass:[NSDictionary class]]) {
				IRSavedDevice *dev = [IRSavedDevice deviceFromDictionary:(NSDictionary *)entry];
				if (dev != nil) {
					[_items addObject:dev];
				}
			}
		}
		return;
	}

	/* First launch: pre-populate Xiaomi TV and China Mobile STB (preserving legacy box index). */
	const struct ir_brand *tv = ir_brand_by_id("xiaomi_tv");
	const struct ir_brand *box = ir_brand_by_id("cmcc_box");
	NSInteger legacyBox = [defaults integerForKey:kLegacyBoxKey];
	NSUInteger boxIdx = (legacyBox >= 0 && legacyBox < (NSInteger)IR_BOXES) ? (NSUInteger)legacyBox : 0;

	if (tv != NULL) {
		[_items addObject:[IRSavedDevice deviceWithBrand:tv name:@"小米电视" presetIndex:0]];
	}
	if (box != NULL) {
		[_items addObject:[IRSavedDevice deviceWithBrand:box name:@"移动机顶盒" presetIndex:boxIdx]];
	}
	[self save];
}

- (void)save
{
	NSMutableArray<NSDictionary *> *encoded = [NSMutableArray arrayWithCapacity:_items.count];

	for (IRSavedDevice *dev in _items) {
		[encoded addObject:[dev toDictionary]];
	}
	[NSUserDefaults.standardUserDefaults setObject:encoded forKey:kSavedDevicesKey];
}

- (IRSavedDevice *)addDeviceForBrand:(const struct ir_brand *)brand
{
	NSString *base = [NSString stringWithUTF8String:brand->title];
	NSUInteger count = 0;

	for (IRSavedDevice *existing in _items) {
		if (strcmp(existing.brandId.UTF8String, brand->id) == 0) {
			count++;
		}
	}
	NSString *name = count == 0 ? base : [NSString stringWithFormat:@"%@ %lu", base, (unsigned long)(count + 1)];
	IRSavedDevice *dev = [IRSavedDevice deviceWithBrand:brand name:name presetIndex:0];

	[_items addObject:dev];
	[self save];
	return dev;
}

- (void)removeDeviceAtIndex:(NSUInteger)index
{
	if (index < _items.count) {
		[_items removeObjectAtIndex:index];
		[self save];
	}
}

@end

#pragma mark - Add Device Picker

@protocol IRAddDeviceDelegate <NSObject>
- (void)addDeviceControllerDidPickBrand:(const struct ir_brand *)brand;
@end

@interface IRAddDeviceViewController : UITableViewController
@property (nonatomic, weak) id<IRAddDeviceDelegate> delegate;
@end

@implementation IRAddDeviceViewController {
	NSArray<NSArray<NSNumber *> *> *_sections;
}

- (instancetype)init
{
	self = [super initWithStyle:UITableViewStyleInsetGrouped];
	if (self != nil) {
		NSMutableArray<NSArray<NSNumber *> *> *groups = [NSMutableArray arrayWithCapacity:IR_CATEGORIES];
		for (unsigned c = 0; c < IR_CATEGORIES; c++) {
			NSMutableArray<NSNumber *> *indices = [NSMutableArray array];
			for (unsigned i = 0; i < IR_BRANDS_COUNT; i++) {
				if (ir_brands[i].category == (enum ir_category)c) {
					[indices addObject:@(i)];
				}
			}
			[groups addObject:indices];
		}
		_sections = groups;
	}
	return self;
}

- (void)viewDidLoad
{
	[super viewDidLoad];
	self.title = @"添加设备";
	self.navigationItem.leftBarButtonItem = [[UIBarButtonItem alloc]
	    initWithBarButtonSystemItem:UIBarButtonSystemItemCancel target:self action:@selector(cancel)];
}

- (void)cancel
{
	[self dismissViewControllerAnimated:YES completion:nil];
}

- (NSInteger)numberOfSectionsInTableView:(__unused UITableView *)tableView
{
	return (NSInteger)_sections.count;
}

- (NSString *)tableView:(__unused UITableView *)tableView titleForHeaderInSection:(NSInteger)section
{
	return [NSString stringWithUTF8String:ir_category_names[section]];
}

- (NSInteger)tableView:(__unused UITableView *)tableView numberOfRowsInSection:(NSInteger)section
{
	return (NSInteger)_sections[(NSUInteger)section].count;
}

- (UITableViewCell *)tableView:(UITableView *)tableView cellForRowAtIndexPath:(NSIndexPath *)indexPath
{
	UITableViewCell *cell = [tableView dequeueReusableCellWithIdentifier:@"brand"];
	NSUInteger idx = _sections[(NSUInteger)indexPath.section][(NSUInteger)indexPath.row].unsignedIntegerValue;
	const struct ir_brand *brand = &ir_brands[idx];

	if (cell == nil) {
		cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleSubtitle reuseIdentifier:@"brand"];
	}
	UIListContentConfiguration *cfg = [cell defaultContentConfiguration];
	cfg.text = [NSString stringWithUTF8String:brand->title];
	cfg.secondaryText = [NSString stringWithUTF8String:brand->subtitle];
	cfg.secondaryTextProperties.color = UIColor.secondaryLabelColor;
	cfg.image = [UIImage systemImageNamed:IRCategorySymbolName(brand->category)];
	cfg.imageProperties.tintColor = UIColor.systemBlueColor;
	cell.contentConfiguration = cfg;
	cell.accessoryType = UITableViewCellAccessoryDisclosureIndicator;
	return cell;
}

- (void)tableView:(UITableView *)tableView didSelectRowAtIndexPath:(NSIndexPath *)indexPath
{
	NSUInteger idx = _sections[(NSUInteger)indexPath.section][(NSUInteger)indexPath.row].unsignedIntegerValue;
	const struct ir_brand *brand = &ir_brands[idx];

	[tableView deselectRowAtIndexPath:indexPath animated:YES];
	[self dismissViewControllerAnimated:YES completion:^{
		[self.delegate addDeviceControllerDidPickBrand:brand];
	}];
}

@end

#pragma mark - Home Screen (My Devices)

@interface IRHomeViewController : UITableViewController <IRAddDeviceDelegate>
@end

@implementation IRHomeViewController

- (instancetype)init
{
	return [super initWithStyle:UITableViewStyleInsetGrouped];
}

- (void)viewDidLoad
{
	[super viewDidLoad];
	self.title = @"遥控器";
	self.navigationItem.largeTitleDisplayMode = UINavigationItemLargeTitleDisplayModeAutomatic;
	self.navigationItem.rightBarButtonItem = [[UIBarButtonItem alloc]
	    initWithBarButtonSystemItem:UIBarButtonSystemItemAdd target:self action:@selector(openPicker)];
	[self updateEmptyState];
}

- (void)viewWillAppear:(BOOL)animated
{
	[super viewWillAppear:animated];
	[self.tableView reloadData];
	[self updateEmptyState];
}

- (void)updateEmptyState
{
	if ([IRDeviceStore sharedStore].devices.count == 0) {
		UILabel *empty = [[UILabel alloc] init];
		empty.text = @"暂无设备\n点击右上角 + 添加遥控器";
		empty.textColor = UIColor.secondaryLabelColor;
		empty.font = [UIFont preferredFontForTextStyle:UIFontTextStyleBody];
		empty.textAlignment = NSTextAlignmentCenter;
		empty.numberOfLines = 0;
		self.tableView.backgroundView = empty;
	} else {
		self.tableView.backgroundView = nil;
	}
}

- (void)openPicker
{
	IRAddDeviceViewController *picker = [[IRAddDeviceViewController alloc] init];
	UINavigationController *nav = [[UINavigationController alloc] initWithRootViewController:picker];

	picker.delegate = self;
	[self presentViewController:nav animated:YES completion:nil];
}

- (void)addDeviceControllerDidPickBrand:(const struct ir_brand *)brand
{
	IRSavedDevice *dev = [[IRDeviceStore sharedStore] addDeviceForBrand:brand];

	[self.tableView reloadData];
	[self updateEmptyState];
	[self.navigationController pushViewController:[[IRRemoteViewController alloc] initWithDevice:dev] animated:YES];
}

- (NSInteger)tableView:(__unused UITableView *)tableView numberOfRowsInSection:(__unused NSInteger)section
{
	return (NSInteger)[IRDeviceStore sharedStore].devices.count;
}

- (UITableViewCell *)tableView:(UITableView *)tableView cellForRowAtIndexPath:(NSIndexPath *)indexPath
{
	UITableViewCell *cell = [tableView dequeueReusableCellWithIdentifier:@"device"];
	IRSavedDevice *dev = [IRDeviceStore sharedStore].devices[(NSUInteger)indexPath.row];
	const struct ir_brand *brand = [dev brand];

	if (cell == nil) {
		cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleSubtitle reuseIdentifier:@"device"];
	}
	UIListContentConfiguration *cfg = [cell defaultContentConfiguration];
	cfg.text = dev.name;
	cfg.secondaryText = [dev statusSubtitle];
	cfg.secondaryTextProperties.color = UIColor.secondaryLabelColor;
	if (brand != NULL) {
		cfg.image = [UIImage systemImageNamed:IRCategorySymbolName(brand->category)];
		cfg.imageProperties.tintColor = UIColor.systemBlueColor;
	}
	cell.contentConfiguration = cfg;
	cell.accessoryType = UITableViewCellAccessoryDisclosureIndicator;
	return cell;
}

- (void)tableView:(UITableView *)tableView didSelectRowAtIndexPath:(NSIndexPath *)indexPath
{
	IRSavedDevice *dev = [IRDeviceStore sharedStore].devices[(NSUInteger)indexPath.row];

	[tableView deselectRowAtIndexPath:indexPath animated:YES];
	[self.navigationController pushViewController:[[IRRemoteViewController alloc] initWithDevice:dev] animated:YES];
}

- (void)tableView:(UITableView *)tableView commitEditingStyle:(UITableViewCellEditingStyle)editingStyle
    forRowAtIndexPath:(NSIndexPath *)indexPath
{
	if (editingStyle == UITableViewCellEditingStyleDelete) {
		[[IRDeviceStore sharedStore] removeDeviceAtIndex:(NSUInteger)indexPath.row];
		[tableView deleteRowsAtIndexPaths:@[indexPath] withRowAnimation:UITableViewRowAnimationAutomatic];
		[self updateEmptyState];
	}
}

@end

#pragma mark - Scene & App Delegates

@interface IRSceneDelegate : UIResponder <UIWindowSceneDelegate>
@property (nonatomic, strong) UIWindow *window;
@end

@implementation IRSceneDelegate

- (void)scene:(UIScene *)scene willConnectToSession:(__unused UISceneSession *)session
    options:(__unused UISceneConnectionOptions *)options
{
	UINavigationController *nav = [[UINavigationController alloc]
	    initWithRootViewController:[[IRHomeViewController alloc] init]];

	nav.navigationBar.prefersLargeTitles = YES;
	self.window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene *)scene];
	self.window.rootViewController = nav;
	[self.window makeKeyAndVisible];
}

@end

@interface IRAppDelegate : UIResponder <UIApplicationDelegate>
@end

@implementation IRAppDelegate
@end

int
main(int argc, char **argv)
{
	@autoreleasepool {
		return UIApplicationMain(argc, argv, nil, NSStringFromClass([IRAppDelegate class]));
	}
}
