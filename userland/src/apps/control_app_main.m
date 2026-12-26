/*
 * control_app_main.m - AnnibaleControl native iOS system control app for HackiOS.
 * Provides live power/charger telemetry, HUD mode switching, Dynamic Island geometry,
 * Touch ID visual style selection, general hardware toggles, an isolated Developer &
 * Experimental section with strict confirmation/allowlist guardrails, and one-tap
 * Reset All to Defaults.
 */
#import "control_app_client.h"
#import "annibale_fod_render.h"

#pragma mark - Helpers

static NSString *
HUDModeTitle(int32_t mode)
{
	switch (mode) {
	case 1: return @"完整卡片";
	case 2: return @"精简条";
	default: return @"关闭";
	}
}

static NSArray<NSString *> *
EnumLabelsForSetting(enum ann_setting_id sid)
{
	switch (sid) {
	case ANN_SET_FB_OVERLAY:
		return @[@"关闭", @"完整卡片", @"精简条"];
	case ANN_SET_FB_STILL:
		return @[@"关闭", @"暂停送帧", @"降 60 Hz"];
	case ANN_SET_ADRENO8_GOVERNOR:
		return @[@"0 经典", @"1 周期动态"];
	case ANN_SET_DDR_SLEEP_MODE:
		return @[@"0 安全", @"1 总线", @"2 降压", @"3 组合"];
	case ANN_SET_PMIC_ADC5:
		return @[@"0 关闭", @"1 只读", @"2 采样"];
	default:
		return @[];
	}
}

static NSString *
FormatIntSettingValue(const struct ann_setting_desc *d, int32_t val)
{
	if (val == 0 && (d->flags & ANN_FLAG_ZERO_OR_RANGE) != 0) {
		return (d->id == ANN_SET_CPUFREQ_MHZ) ? @"不限 (全频)" : @"关闭 (0)";
	}
	if (d->id == ANN_SET_TORCH_MAX_S) {
		return val == 0 ? @"不限时" : [NSString stringWithFormat:@"%d 秒", val];
	}
	if (d->id == ANN_SET_GPU_TARGET) {
		return [NSString stringWithFormat:@"%d‰ (%d%%)", val, val / 10];
	}
	if (d->id == ANN_SET_CPUFREQ_GET_MS) {
		return val == 0 ? @"关闭" : [NSString stringWithFormat:@"%d ms", val];
	}
	if (d->id == ANN_SET_UFS_NATIVE_SPIN) {
		return [NSString stringWithFormat:@"%d µs", val];
	}
	if (d->id == ANN_SET_CPUFREQ_BOOST || d->id == ANN_SET_CPUFREQ_MHZ || d->id == ANN_SET_CPUFREQ_DDR_MHZ) {
		return [NSString stringWithFormat:@"%d MHz", val];
	}
	return [NSString stringWithFormat:@"%d", val];
}

#pragma mark - Power & HUD View Controller

@interface AnnibalePowerHudViewController : UITableViewController
@end

@implementation AnnibalePowerHudViewController {
	AnnibaleTelemetry *_telemetry;
	NSTimer *_timer;
}

- (instancetype)init
{
	return [super initWithStyle:UITableViewStyleInsetGrouped];
}

- (void)viewDidLoad
{
	[super viewDidLoad];
	self.title = @"电源与悬浮窗";
	self.navigationItem.largeTitleDisplayMode = UINavigationItemLargeTitleDisplayModeNever;
	_telemetry = [[AnnibaleSettingsClient sharedClient] readLiveTelemetry];
}

- (void)viewWillAppear:(BOOL)animated
{
	[super viewWillAppear:animated];
	[self pollTelemetry];
	_timer = [NSTimer scheduledTimerWithTimeInterval:1.5 target:self
	    selector:@selector(pollTelemetry) userInfo:nil repeats:YES];
}

- (void)viewWillDisappear:(BOOL)animated
{
	[super viewWillDisappear:animated];
	[_timer invalidate];
	_timer = nil;
}

- (void)pollTelemetry
{
	_telemetry = [[AnnibaleSettingsClient sharedClient] readLiveTelemetry];
	[self.tableView reloadSections:[NSIndexSet indexSetWithIndex:2]
	              withRowAnimation:UITableViewRowAnimationNone];
}

- (void)hudModeChanged:(UISegmentedControl *)seg
{
	int32_t mode = (int32_t)seg.selectedSegmentIndex;
	[[AnnibaleSettingsClient sharedClient] setSettingID:ANN_SET_FB_OVERLAY value:mode
	    completion:^(BOOL ok, BOOL applied, BOOL reboot, NSString *msg) {
		(void)applied;
		(void)reboot;
		if (!ok && msg.length > 0) {
			UIAlertController *ac = [UIAlertController alertControllerWithTitle:@"无法切换悬浮窗"
			    message:msg preferredStyle:UIAlertControllerStyleAlert];
			[ac addAction:[UIAlertAction actionWithTitle:@"好" style:UIAlertActionStyleDefault handler:nil]];
			[self presentViewController:ac animated:YES completion:nil];
			[self.tableView reloadData];
		}
	}];
}

- (void)batteryOnlyChanged:(UISwitch *)sw
{
	int32_t v = sw.isOn ? 1 : 0;
	[[AnnibaleSettingsClient sharedClient] setSettingID:ANN_SET_BATTERY_ONLY value:v
	    completion:^(BOOL ok, BOOL applied, BOOL reboot, NSString *msg) {
		(void)applied;
		(void)reboot;
		if (!ok && msg.length > 0) {
			sw.on = !sw.isOn;
			UIAlertController *ac = [UIAlertController alertControllerWithTitle:@"无法切换供电模式"
			    message:msg preferredStyle:UIAlertControllerStyleAlert];
			[ac addAction:[UIAlertAction actionWithTitle:@"好" style:UIAlertActionStyleDefault handler:nil]];
			[self presentViewController:ac animated:YES completion:nil];
		} else {
			[self pollTelemetry];
		}
	}];
}

- (NSInteger)numberOfSectionsInTableView:(__unused UITableView *)tableView
{
	return 3;
}

- (NSString *)tableView:(__unused UITableView *)tableView titleForHeaderInSection:(NSInteger)section
{
	switch (section) {
	case 0: return @"顶部性能悬浮窗";
	case 1: return @"充电控制";
	case 2: return @"实时电池与电源状态";
	default: return nil;
	}
}

- (NSString *)tableView:(__unused UITableView *)tableView titleForFooterInSection:(NSInteger)section
{
	if (section == 0) {
		return @"完整卡片显示帧率、功耗、温度与内存；精简条仅占单行。设置重启后保留。";
	}
	if (section == 1) {
		return @"开启「仅电池供电」后暂停 USB 充电，便于读取整机真实放电功率；为避免耗尽无法开机，此项重启后自动关闭。";
	}
	return nil;
}

- (NSInteger)tableView:(__unused UITableView *)tableView numberOfRowsInSection:(NSInteger)section
{
	switch (section) {
	case 0: return 1;
	case 1: return 1;
	case 2: return _telemetry.chargerStateText.length > 0 ? 6 : 5;
	default: return 0;
	}
}

- (UITableViewCell *)tableView:(__unused UITableView *)tableView cellForRowAtIndexPath:(NSIndexPath *)indexPath
{
	AnnibaleSettingsClient *client = [AnnibaleSettingsClient sharedClient];

	if (indexPath.section == 0) {
		UITableViewCell *cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleDefault reuseIdentifier:nil];
		cell.selectionStyle = UITableViewCellSelectionStyleNone;
		UISegmentedControl *seg = [[UISegmentedControl alloc] initWithItems:@[@"关闭", @"完整卡片", @"精简条"]];
		int32_t cur = [client valueForID:ANN_SET_FB_OVERLAY];
		seg.selectedSegmentIndex = (cur >= 0 && cur <= 2) ? cur : 0;
		[seg addTarget:self action:@selector(hudModeChanged:) forControlEvents:UIControlEventValueChanged];
		seg.translatesAutoresizingMaskIntoConstraints = NO;
		[cell.contentView addSubview:seg];
		[NSLayoutConstraint activateConstraints:@[
			[seg.topAnchor constraintEqualToAnchor:cell.contentView.topAnchor constant:10],
			[seg.bottomAnchor constraintEqualToAnchor:cell.contentView.bottomAnchor constant:-10],
			[seg.leadingAnchor constraintEqualToAnchor:cell.contentView.leadingAnchor constant:16],
			[seg.trailingAnchor constraintEqualToAnchor:cell.contentView.trailingAnchor constant:-16],
		]];
		return cell;
	}

	if (indexPath.section == 1) {
		UITableViewCell *cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleSubtitle reuseIdentifier:nil];
		cell.selectionStyle = UITableViewCellSelectionStyleNone;
		BOOL liveBatOnly = _telemetry.batteryOnlyValid
		    ? _telemetry.batteryOnly
		    : ([client valueForID:ANN_SET_BATTERY_ONLY] != 0);
		UIListContentConfiguration *cfg = [cell defaultContentConfiguration];
		cfg.text = @"仅电池供电（暂停充电）";
		cfg.secondaryText = liveBatOnly ? @"当前已暂停 USB 充入" : @"正常接电充电";
		cfg.secondaryTextProperties.color = UIColor.secondaryLabelColor;
		cell.contentConfiguration = cfg;
		UISwitch *sw = [[UISwitch alloc] init];
		sw.on = liveBatOnly;
		[sw addTarget:self action:@selector(batteryOnlyChanged:) forControlEvents:UIControlEventValueChanged];
		cell.accessoryView = sw;
		return cell;
	}

	UITableViewCell *cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleValue1 reuseIdentifier:nil];
	cell.selectionStyle = UITableViewCellSelectionStyleNone;
	UIListContentConfiguration *cfg = [UIListContentConfiguration valueCellConfiguration];
	cfg.secondaryTextProperties.font = [UIFont monospacedDigitSystemFontOfSize:15 weight:UIFontWeightRegular];

	switch (indexPath.row) {
	case 0:
		cfg.text = @"供电状态与电量";
		cfg.secondaryText = _telemetry.batteryPresent
		    ? [NSString stringWithFormat:@"%@ · %d%%", [_telemetry powerBadgeText], _telemetry.socPct]
		    : @"暂无读数";
		break;
	case 1: {
		cfg.text = @"电池净功率 / 电流";
		double watts = [_telemetry netPowerWatts];
		cfg.secondaryText = _telemetry.batteryPresent
		    ? [NSString stringWithFormat:@"%+.2f W (%+d mA)", watts, _telemetry.currentMa]
		    : @"--";
		break;
	}
	case 2:
		cfg.text = @"电池电压 / 温度";
		cfg.secondaryText = (_telemetry.voltageMv > 0)
		    ? [NSString stringWithFormat:@"%.3f V · %d°C", (double)_telemetry.voltageMv / 1000.0, _telemetry.tempC]
		    : @"--";
		break;
	case 3: {
		cfg.text = @"循环次数与健康度";
		NSInteger health = [_telemetry batteryHealthPercent];
		cfg.secondaryText = (health > 0)
		    ? [NSString stringWithFormat:@"%d 次 · %ld%%", _telemetry.cycles, (long)health]
		    : [NSString stringWithFormat:@"%d 次", _telemetry.cycles];
		break;
	}
	case 4:
		cfg.text = @"背光温控上限";
		cfg.secondaryText = _telemetry.backlightCapText.length > 0 ? _telemetry.backlightCapText : @"未限幅";
		break;
	default:
		cfg.text = @"充电器详情";
		cfg.secondaryText = _telemetry.chargerStateText;
		break;
	}
	cell.contentConfiguration = cfg;
	return cell;
}

@end

#pragma mark - Catalog Section View Controller (General / Developer)

@interface AnnibaleCatalogSectionViewController : UITableViewController
- (instancetype)initWithGroup:(enum ann_setting_group)group title:(NSString *)title;
@end

@implementation AnnibaleCatalogSectionViewController {
	enum ann_setting_group _group;
	NSArray<NSNumber *> *_runtimeIDs;
	NSArray<NSNumber *> *_bootIDs;
}

- (instancetype)initWithGroup:(enum ann_setting_group)group title:(NSString *)title
{
	self = [super initWithStyle:UITableViewStyleInsetGrouped];
	if (self != nil) {
		_group = group;
		self.title = title;
		NSMutableArray<NSNumber *> *rt = [NSMutableArray array];
		NSMutableArray<NSNumber *> *bt = [NSMutableArray array];
		for (size_t i = 0; i < ann_settings_count(); i++) {
			const struct ann_setting_desc *d = ann_settings_desc((enum ann_setting_id)i);
			if (d == NULL || d->group != group) {
				continue;
			}
			if ((d->flags & ANN_FLAG_REBOOT) != 0) {
				[bt addObject:@(d->id)];
			} else {
				[rt addObject:@(d->id)];
			}
		}
		_runtimeIDs = rt;
		_bootIDs = bt;
	}
	return self;
}

- (void)viewDidLoad
{
	[super viewDidLoad];
	self.navigationItem.largeTitleDisplayMode = UINavigationItemLargeTitleDisplayModeNever;
}

- (void)viewWillAppear:(BOOL)animated
{
	[super viewWillAppear:animated];
	[self.tableView reloadData];
}

- (void)commitSetting:(enum ann_setting_id)sid value:(int32_t)val revertBlock:(nullable dispatch_block_t)revert
{
	[[AnnibaleSettingsClient sharedClient] setSettingID:sid value:val
	    completion:^(BOOL ok, BOOL applied, BOOL reboot, NSString *msg) {
		(void)applied;
		(void)reboot;
		if (!ok) {
			if (revert != nil) revert();
			UIAlertController *ac = [UIAlertController alertControllerWithTitle:@"修改未生效"
			    message:(msg ?: @"请检查系统控制服务是否运行") preferredStyle:UIAlertControllerStyleAlert];
			[ac addAction:[UIAlertAction actionWithTitle:@"好" style:UIAlertActionStyleDefault handler:nil]];
			[self presentViewController:ac animated:YES completion:nil];
		} else {
			[self.tableView reloadData];
		}
	}];
}

- (void)requestChangeForSetting:(const struct ann_setting_desc *)d
                       newValue:(int32_t)val
                    revertBlock:(nullable dispatch_block_t)revert
{
	if ((d->flags & ANN_FLAG_CONFIRM) != 0 && val != d->default_val) {
		NSString *title = [NSString stringWithFormat:@"确认启用「%s」？", d->title];
		NSString *body = (d->flags & ANN_FLAG_REBOOT) != 0
		    ? @"此项为实验性内核选项，将写入安全白名单并在下次重启时生效。如出现异常，可随时使用「恢复全部出厂默认」清除。"
		    : @"此项为实验性底层开关，可能改变待机或功耗行为。确认继续吗？";
		UIAlertController *ac = [UIAlertController alertControllerWithTitle:title
		    message:body preferredStyle:UIAlertControllerStyleAlert];
		[ac addAction:[UIAlertAction actionWithTitle:@"取消" style:UIAlertActionStyleCancel handler:^(__unused UIAlertAction *a) {
			if (revert != nil) revert();
		}]];
		[ac addAction:[UIAlertAction actionWithTitle:@"确认应用" style:UIAlertActionStyleDestructive handler:^(__unused UIAlertAction *a) {
			[self commitSetting:d->id value:val revertBlock:revert];
		}]];
		[self presentViewController:ac animated:YES completion:nil];
		return;
	}
	[self commitSetting:d->id value:val revertBlock:revert];
}

- (void)boolSwitchChanged:(UISwitch *)sw
{
	const struct ann_setting_desc *d = ann_settings_desc((enum ann_setting_id)sw.tag);
	if (d == NULL) return;
	BOOL wantOn = sw.isOn;
	[self requestChangeForSetting:d newValue:(wantOn ? 1 : 0) revertBlock:^{
		sw.on = !wantOn;
	}];
}

- (void)enumSegChanged:(UISegmentedControl *)seg
{
	const struct ann_setting_desc *d = ann_settings_desc((enum ann_setting_id)seg.tag);
	if (d == NULL) return;
	int32_t prev = [[AnnibaleSettingsClient sharedClient] valueForID:d->id];
	int32_t next = (int32_t)seg.selectedSegmentIndex;
	[self requestChangeForSetting:d newValue:next revertBlock:^{
		seg.selectedSegmentIndex = prev;
	}];
}

- (void)promptIntSetting:(const struct ann_setting_desc *)d
{
	int32_t cur = [[AnnibaleSettingsClient sharedClient] valueForID:d->id];
	NSString *rangeText = (d->flags & ANN_FLAG_ZERO_OR_RANGE) != 0
	    ? [NSString stringWithFormat:@"允许输入 0（默认/关闭）或 %d 至 %d", d->min_val, d->max_val]
	    : [NSString stringWithFormat:@"允许范围：%d 至 %d", d->min_val, d->max_val];
	UIAlertController *ac = [UIAlertController alertControllerWithTitle:[NSString stringWithUTF8String:d->title]
	    message:rangeText preferredStyle:UIAlertControllerStyleAlert];
	[ac addTextFieldWithConfigurationHandler:^(UITextField *tf) {
		tf.keyboardType = UIKeyboardTypeNumberPad;
		tf.text = [NSString stringWithFormat:@"%d", cur];
		tf.clearButtonMode = UITextFieldViewModeWhileEditing;
	}];
	[ac addAction:[UIAlertAction actionWithTitle:@"取消" style:UIAlertActionStyleCancel handler:nil]];
	[ac addAction:[UIAlertAction actionWithTitle:@"恢复默认" style:UIAlertActionStyleDefault handler:^(__unused UIAlertAction *a) {
		[self commitSetting:d->id value:d->default_val revertBlock:nil];
	}]];
	[ac addAction:[UIAlertAction actionWithTitle:@"应用" style:UIAlertActionStyleDefault handler:^(__unused UIAlertAction *a) {
		NSString *raw = ac.textFields.firstObject.text ?: @"";
		int32_t parsed = 0;
		if (!ann_parse_int32(raw.UTF8String, &parsed) || !ann_setting_value_valid(d, parsed)) {
			UIAlertController *err = [UIAlertController alertControllerWithTitle:@"数值超出安全范围"
			    message:rangeText preferredStyle:UIAlertControllerStyleAlert];
			[err addAction:[UIAlertAction actionWithTitle:@"好" style:UIAlertActionStyleDefault handler:nil]];
			[self presentViewController:err animated:YES completion:nil];
			return;
		}
		[self requestChangeForSetting:d newValue:parsed revertBlock:nil];
	}]];
	[self presentViewController:ac animated:YES completion:nil];
}

- (NSInteger)numberOfSectionsInTableView:(__unused UITableView *)tableView
{
	return (_group == ANN_GROUP_DEVELOPER) ? 4 : 3;
}

- (NSString *)tableView:(__unused UITableView *)tableView titleForHeaderInSection:(NSInteger)section
{
	if (section == 0) return @"即时生效（运行时）";
	if (section == 1) return @"重启后生效（安全 NVRAM 白名单）";
	if (_group == ANN_GROUP_DEVELOPER && section == 2) return @"已暂存的启动参数覆盖";
	return nil;
}

- (NSString *)tableView:(__unused UITableView *)tableView titleForFooterInSection:(NSInteger)section
{
	if (_group == ANN_GROUP_DEVELOPER && section == 1) {
		return @"仅受白名单保护的安全内核开关可写入 NVRAM；引导根卷、存储与恢复参数永远不会被修改。";
	}
	return nil;
}

- (NSInteger)tableView:(__unused UITableView *)tableView numberOfRowsInSection:(NSInteger)section
{
	if (section == 0) return (NSInteger)_runtimeIDs.count;
	if (section == 1) return (NSInteger)_bootIDs.count;
	return 1;
}

- (const struct ann_setting_desc *)descForIndexPath:(NSIndexPath *)indexPath
{
	NSArray<NSNumber *> *arr = (indexPath.section == 0) ? _runtimeIDs : _bootIDs;
	if ((NSUInteger)indexPath.row >= arr.count) return NULL;
	return ann_settings_desc((enum ann_setting_id)arr[(NSUInteger)indexPath.row].intValue);
}

- (UITableViewCell *)tableView:(__unused UITableView *)tableView cellForRowAtIndexPath:(NSIndexPath *)indexPath
{
	AnnibaleSettingsClient *client = [AnnibaleSettingsClient sharedClient];

	if (indexPath.section == 0 || indexPath.section == 1) {
		const struct ann_setting_desc *d = [self descForIndexPath:indexPath];
		int32_t cur = [client valueForID:d->id];

		if (d->kind == ANN_KIND_BOOL) {
			UITableViewCell *cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleSubtitle reuseIdentifier:nil];
			cell.selectionStyle = UITableViewCellSelectionStyleNone;
			UIListContentConfiguration *cfg = [cell defaultContentConfiguration];
			cfg.text = [NSString stringWithUTF8String:d->title];
			cfg.secondaryText = [NSString stringWithUTF8String:d->subtitle];
			cfg.secondaryTextProperties.color = UIColor.secondaryLabelColor;
			cell.contentConfiguration = cfg;
			UISwitch *sw = [[UISwitch alloc] init];
			sw.tag = (NSInteger)d->id;
			sw.on = (cur != 0);
			[sw addTarget:self action:@selector(boolSwitchChanged:) forControlEvents:UIControlEventValueChanged];
			cell.accessoryView = sw;
			return cell;
		}
		if (d->kind == ANN_KIND_ENUM) {
			UITableViewCell *cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleDefault reuseIdentifier:nil];
			cell.selectionStyle = UITableViewCellSelectionStyleNone;
			UILabel *t = [[UILabel alloc] init];
			t.text = [NSString stringWithUTF8String:d->title];
			t.font = [UIFont preferredFontForTextStyle:UIFontTextStyleBody];
			UILabel *sub = [[UILabel alloc] init];
			sub.text = [NSString stringWithUTF8String:d->subtitle];
			sub.textColor = UIColor.secondaryLabelColor;
			sub.font = [UIFont preferredFontForTextStyle:UIFontTextStyleCaption1];
			sub.numberOfLines = 0;
			UISegmentedControl *seg = [[UISegmentedControl alloc] initWithItems:EnumLabelsForSetting(d->id)];
			seg.tag = (NSInteger)d->id;
			if (cur >= 0 && cur < (int32_t)seg.numberOfSegments) {
				seg.selectedSegmentIndex = cur;
			}
			[seg addTarget:self action:@selector(enumSegChanged:) forControlEvents:UIControlEventValueChanged];
			UIStackView *stack = [[UIStackView alloc] initWithArrangedSubviews:@[t, sub, seg]];
			stack.axis = UILayoutConstraintAxisVertical;
			stack.spacing = 6;
			stack.translatesAutoresizingMaskIntoConstraints = NO;
			[cell.contentView addSubview:stack];
			[NSLayoutConstraint activateConstraints:@[
				[stack.topAnchor constraintEqualToAnchor:cell.contentView.topAnchor constant:10],
				[stack.bottomAnchor constraintEqualToAnchor:cell.contentView.bottomAnchor constant:-10],
				[stack.leadingAnchor constraintEqualToAnchor:cell.contentView.leadingAnchor constant:16],
				[stack.trailingAnchor constraintEqualToAnchor:cell.contentView.trailingAnchor constant:-16],
			]];
			return cell;
		}

		UITableViewCell *cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleValue1 reuseIdentifier:nil];
		UIListContentConfiguration *cfg = [UIListContentConfiguration valueCellConfiguration];
		cfg.text = [NSString stringWithUTF8String:d->title];
		cfg.secondaryText = FormatIntSettingValue(d, cur);
		cfg.secondaryTextProperties.font = [UIFont monospacedDigitSystemFontOfSize:15 weight:UIFontWeightMedium];
		cell.contentConfiguration = cfg;
		cell.accessoryType = UITableViewCellAccessoryDisclosureIndicator;
		return cell;
	}

	if (_group == ANN_GROUP_DEVELOPER && indexPath.section == 2) {
		UITableViewCell *cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleSubtitle reuseIdentifier:nil];
		cell.selectionStyle = UITableViewCellSelectionStyleNone;
		NSString *ba = client.stagedBootargs;
		UIListContentConfiguration *cfg = [cell defaultContentConfiguration];
		cfg.text = ba.length > 0 ? ba : @"（空 · 全部使用出厂默认参数）";
		cfg.textProperties.font = [UIFont monospacedSystemFontOfSize:13 weight:UIFontWeightRegular];
		cfg.textProperties.numberOfLines = 0;
		cfg.secondaryText = @"NVRAM annibale-boot-args";
		cfg.secondaryTextProperties.color = UIColor.secondaryLabelColor;
		cell.contentConfiguration = cfg;
		return cell;
	}

	UITableViewCell *reset = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleDefault reuseIdentifier:nil];
	UIListContentConfiguration *rcfg = [reset defaultContentConfiguration];
	rcfg.text = (_group == ANN_GROUP_DEVELOPER) ? @"重置全部开发者选项" : @"重置本页为默认";
	rcfg.textProperties.color = UIColor.systemRedColor;
	rcfg.textProperties.alignment = UIListContentTextAlignmentCenter;
	reset.contentConfiguration = rcfg;
	return reset;
}

- (void)tableView:(UITableView *)tableView didSelectRowAtIndexPath:(NSIndexPath *)indexPath
{
	[tableView deselectRowAtIndexPath:indexPath animated:YES];
	if (indexPath.section == 0 || indexPath.section == 1) {
		const struct ann_setting_desc *d = [self descForIndexPath:indexPath];
		if (d != NULL && d->kind == ANN_KIND_INT) {
			[self promptIntSetting:d];
		}
		return;
	}
	NSInteger resetSec = (_group == ANN_GROUP_DEVELOPER) ? 3 : 2;
	if (indexPath.section == resetSec) {
		[[AnnibaleSettingsClient sharedClient] resetGroup:_group completion:^(__unused BOOL ok, __unused BOOL a, __unused BOOL r, __unused NSString *m) {
			[self.tableView reloadData];
		}];
	}
}

@end

#pragma mark - Home Screen

@interface AnnibaleHomeViewController : UITableViewController
@end

@implementation AnnibaleHomeViewController {
	AnnibaleTelemetry *_telemetry;
	NSTimer *_timer;
	UILabel *_socLabel;
	UILabel *_badgeLabel;
	UILabel *_metricsLabel;
	UILabel *_daemonLabel;
}

- (instancetype)init
{
	return [super initWithStyle:UITableViewStyleInsetGrouped];
}

- (void)viewDidLoad
{
	[super viewDidLoad];
	self.title = @"K90 控制";
	self.navigationItem.largeTitleDisplayMode = UINavigationItemLargeTitleDisplayModeAutomatic;
	self.navigationItem.rightBarButtonItem = [[UIBarButtonItem alloc]
	    initWithBarButtonSystemItem:UIBarButtonSystemItemRefresh target:self action:@selector(manualRefresh)];
	[self buildHeaderCard];
	_telemetry = [[AnnibaleSettingsClient sharedClient] readLiveTelemetry];
	[self updateHeaderCard];
}

- (void)viewWillAppear:(BOOL)animated
{
	[super viewWillAppear:animated];
	[self manualRefresh];
	_timer = [NSTimer scheduledTimerWithTimeInterval:2.0 target:self
	    selector:@selector(refreshTelemetryOnly) userInfo:nil repeats:YES];
}

- (void)viewWillDisappear:(BOOL)animated
{
	[super viewWillDisappear:animated];
	[_timer invalidate];
	_timer = nil;
}

- (void)buildHeaderCard
{
	UIView *wrapper = [[UIView alloc] initWithFrame:CGRectMake(0, 0, self.view.bounds.size.width, 134)];
	UIView *card = [[UIView alloc] init];
	card.backgroundColor = UIColor.secondarySystemGroupedBackgroundColor;
	card.layer.cornerRadius = 18.0;
	card.layer.cornerCurve = kCACornerCurveContinuous;
	card.translatesAutoresizingMaskIntoConstraints = NO;
	[wrapper addSubview:card];

	_socLabel = [[UILabel alloc] init];
	_socLabel.font = [UIFont monospacedDigitSystemFontOfSize:30 weight:UIFontWeightBold];

	_badgeLabel = [[UILabel alloc] init];
	_badgeLabel.font = [UIFont preferredFontForTextStyle:UIFontTextStyleSubheadline];
	_badgeLabel.textColor = UIColor.systemBlueColor;

	_daemonLabel = [[UILabel alloc] init];
	_daemonLabel.font = [UIFont preferredFontForTextStyle:UIFontTextStyleCaption1];
	_daemonLabel.textColor = UIColor.secondaryLabelColor;

	UIStackView *topRow = [[UIStackView alloc] initWithArrangedSubviews:@[_socLabel, _badgeLabel]];
	topRow.axis = UILayoutConstraintAxisHorizontal;
	topRow.spacing = 10;
	topRow.alignment = UIStackViewAlignmentFirstBaseline;

	UIStackView *headerRow = [[UIStackView alloc] initWithArrangedSubviews:@[topRow, _daemonLabel]];
	headerRow.axis = UILayoutConstraintAxisHorizontal;
	headerRow.distribution = UIStackViewDistributionEqualSpacing;
	headerRow.alignment = UIStackViewAlignmentCenter;

	_metricsLabel = [[UILabel alloc] init];
	_metricsLabel.font = [UIFont monospacedDigitSystemFontOfSize:13 weight:UIFontWeightRegular];
	_metricsLabel.textColor = UIColor.secondaryLabelColor;
	_metricsLabel.numberOfLines = 2;

	UIStackView *v = [[UIStackView alloc] initWithArrangedSubviews:@[headerRow, _metricsLabel]];
	v.axis = UILayoutConstraintAxisVertical;
	v.spacing = 8;
	v.translatesAutoresizingMaskIntoConstraints = NO;
	[card addSubview:v];

	[NSLayoutConstraint activateConstraints:@[
		[card.topAnchor constraintEqualToAnchor:wrapper.topAnchor constant:8],
		[card.bottomAnchor constraintEqualToAnchor:wrapper.bottomAnchor constant:-4],
		[card.leadingAnchor constraintEqualToAnchor:wrapper.leadingAnchor constant:20],
		[card.trailingAnchor constraintEqualToAnchor:wrapper.trailingAnchor constant:-20],
		[v.topAnchor constraintEqualToAnchor:card.topAnchor constant:14],
		[v.bottomAnchor constraintEqualToAnchor:card.bottomAnchor constant:-14],
		[v.leadingAnchor constraintEqualToAnchor:card.leadingAnchor constant:16],
		[v.trailingAnchor constraintEqualToAnchor:card.trailingAnchor constant:-16],
	]];
	self.tableView.tableHeaderView = wrapper;
}

- (void)updateHeaderCard
{
	AnnibaleSettingsClient *client = [AnnibaleSettingsClient sharedClient];
	if (_telemetry.batteryPresent && _telemetry.socPct >= 0) {
		_socLabel.text = [NSString stringWithFormat:@"%d%%", _telemetry.socPct];
		_badgeLabel.text = [_telemetry powerBadgeText];
		_badgeLabel.textColor = _telemetry.batteryOnly ? UIColor.systemTealColor
		    : (_telemetry.charging ? UIColor.systemGreenColor : UIColor.secondaryLabelColor);
		double watts = [_telemetry netPowerWatts];
		_metricsLabel.text = [NSString stringWithFormat:@"%.2f V · %+d mA (%+.2f W) · 电池 %d°C\n性能悬浮窗：%@ · 循环 %d 次",
		    (double)_telemetry.voltageMv / 1000.0, _telemetry.currentMa, watts, _telemetry.tempC,
		    HUDModeTitle([client valueForID:ANN_SET_FB_OVERLAY]), _telemetry.cycles];
	} else {
		_socLabel.text = @"K90";
		_badgeLabel.text = @"实时遥测就绪";
		_badgeLabel.textColor = UIColor.secondaryLabelColor;
		_metricsLabel.text = @"性能悬浮窗、灵动岛、Touch ID 样式与系统参数均可实时管理";
	}
	_daemonLabel.text = client.daemonConnected ? @"● 服务在线" : @"● 只读预览";
	_daemonLabel.textColor = client.daemonConnected ? UIColor.systemGreenColor : UIColor.systemOrangeColor;
}

- (void)refreshTelemetryOnly
{
	_telemetry = [[AnnibaleSettingsClient sharedClient] readLiveTelemetry];
	[self updateHeaderCard];
}

- (void)manualRefresh
{
	_telemetry = [[AnnibaleSettingsClient sharedClient] readLiveTelemetry];
	[[AnnibaleSettingsClient sharedClient] refreshAllWithCompletion:^(__unused BOOL connected) {
		[self updateHeaderCard];
		[self.tableView reloadData];
	}];
}

- (void)confirmResetAll
{
	UIAlertController *ac = [UIAlertController alertControllerWithTitle:@"恢复全部出厂默认？"
	    message:@"将重置所有运行时选项、灵动岛坐标、Touch ID 样式，并清空 NVRAM 中的自定义启动参数覆盖。"
	    preferredStyle:UIAlertControllerStyleActionSheet];
	[ac addAction:[UIAlertAction actionWithTitle:@"恢复全部默认" style:UIAlertActionStyleDestructive handler:^(__unused UIAlertAction *a) {
		[[AnnibaleSettingsClient sharedClient] resetAllWithCompletion:^(BOOL ok, __unused BOOL ap, __unused BOOL rb, NSString *msg) {
			[self manualRefresh];
			UIAlertController *done = [UIAlertController alertControllerWithTitle:(ok ? @"已恢复出厂默认" : @"重置失败")
			    message:(ok ? @"运行时项已立即恢复，NVRAM 启动覆盖已清空。" : (msg ?: @""))
			    preferredStyle:UIAlertControllerStyleAlert];
			[done addAction:[UIAlertAction actionWithTitle:@"好" style:UIAlertActionStyleDefault handler:nil]];
			[self presentViewController:done animated:YES completion:nil];
		}];
	}]];
	[ac addAction:[UIAlertAction actionWithTitle:@"取消" style:UIAlertActionStyleCancel handler:nil]];
	[self presentViewController:ac animated:YES completion:nil];
}

#pragma mark - UITableViewDataSource

- (BOOL)showsPendingRebootSection
{
	return [[AnnibaleSettingsClient sharedClient] hasPendingRebootBootargs:_telemetry.activeBootargs];
}

- (NSInteger)numberOfSectionsInTableView:(__unused UITableView *)tableView
{
	return [self showsPendingRebootSection] ? 5 : 4;
}

- (NSInteger)logicalSection:(NSInteger)section
{
	if ([self showsPendingRebootSection]) {
		return section - 1;
	}
	return section;
}

- (NSString *)tableView:(__unused UITableView *)tableView titleForHeaderInSection:(NSInteger)section
{
	NSInteger ls = [self logicalSection:section];
	switch (ls) {
	case -1: return @"待重启生效";
	case 0: return @"外观与核心控制";
	case 1: return @"系统与硬件特性";
	case 2: return @"开发者与实验选项";
	default: return nil;
	}
}

- (NSInteger)tableView:(__unused UITableView *)tableView numberOfRowsInSection:(NSInteger)section
{
	NSInteger ls = [self logicalSection:section];
	if (ls == 0) return 3;
	if (ls == 1) return 2;
	return 1;
}

- (UITableViewCell *)tableView:(UITableView *)tableView cellForRowAtIndexPath:(NSIndexPath *)indexPath
{
	AnnibaleSettingsClient *client = [AnnibaleSettingsClient sharedClient];
	NSInteger ls = [self logicalSection:indexPath.section];

	if (ls == -1) {
		UITableViewCell *cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleSubtitle reuseIdentifier:nil];
		cell.selectionStyle = UITableViewCellSelectionStyleNone;
		UIListContentConfiguration *cfg = [cell defaultContentConfiguration];
		cfg.text = @"部分启动参数将在下次重启后生效";
		cfg.secondaryText = client.stagedBootargs.length > 0
		    ? client.stagedBootargs
		    : @"已恢复默认，重启后清除启动参数覆盖";
		cfg.secondaryTextProperties.font = [UIFont monospacedSystemFontOfSize:12 weight:UIFontWeightRegular];
		cfg.secondaryTextProperties.color = UIColor.secondaryLabelColor;
		cfg.image = [UIImage systemImageNamed:@"arrow.triangle.2.circlepath.circle.fill"];
		cfg.imageProperties.tintColor = UIColor.systemOrangeColor;
		cell.contentConfiguration = cfg;
		return cell;
	}

	if (ls == 3) {
		UITableViewCell *cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleDefault reuseIdentifier:nil];
		UIListContentConfiguration *cfg = [cell defaultContentConfiguration];
		cfg.text = @"恢复全部出厂默认";
		cfg.textProperties.color = UIColor.systemRedColor;
		cfg.textProperties.alignment = UIListContentTextAlignmentCenter;
		cell.contentConfiguration = cfg;
		return cell;
	}

	UITableViewCell *cell = [tableView dequeueReusableCellWithIdentifier:@"nav"];
	if (cell == nil) {
		cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleValue1 reuseIdentifier:@"nav"];
	}
	UIListContentConfiguration *cfg = [UIListContentConfiguration valueCellConfiguration];
	cell.accessoryType = UITableViewCellAccessoryDisclosureIndicator;

	if (ls == 0 && indexPath.row == 0) {
		cfg.text = @"电源与性能悬浮窗";
		cfg.secondaryText = HUDModeTitle([client valueForID:ANN_SET_FB_OVERLAY]);
		cfg.image = [UIImage systemImageNamed:@"gauge.with.dots.needle.67percent"];
		cfg.imageProperties.tintColor = UIColor.systemGreenColor;
	} else if (ls == 0 && indexPath.row == 1) {
		struct ann_island_rect r = [client currentIsland];
		cfg.text = @"灵动岛与显示遮罩";
		cfg.secondaryText = r.enabled ? [NSString stringWithFormat:@"%d×%d", r.w, r.h] : @"已关闭";
		cfg.image = [UIImage systemImageNamed:@"capsule.portrait.tophalf.filled"];
		cfg.imageProperties.tintColor = UIColor.systemIndigoColor;
	} else if (ls == 0 && indexPath.row == 2) {
		struct ann_fod_config f = [client currentFOD];
		cfg.text = @"Touch ID 屏下样式";
		cfg.secondaryText = [NSString stringWithUTF8String:ann_fod_style_title(f.style)];
		cfg.image = [UIImage systemImageNamed:@"touchid"];
		cfg.imageProperties.tintColor = UIColor.systemCyanColor;
	} else if (ls == 1 && indexPath.row == 0) {
		cfg.text = @"常规硬件与系统特性";
		cfg.secondaryText = @"天气、Wi-Fi、外设";
		cfg.image = [UIImage systemImageNamed:@"switch.2"];
		cfg.imageProperties.tintColor = UIColor.systemBlueColor;
	} else if (ls == 1 && indexPath.row == 1) {
		cfg.text = @"导出脱敏诊断报告";
		cfg.secondaryText = @"一键脱敏与分享";
		cfg.image = [UIImage systemImageNamed:@"doc.text.magnifyingglass"];
		cfg.imageProperties.tintColor = UIColor.systemTealColor;
	} else {
		cfg.text = @"开发者与实验选项";
		cfg.secondaryText = client.stagedBootargs.length > 0 ? @"已配置" : @"默认";
		cfg.image = [UIImage systemImageNamed:@"wrench.and.screwdriver.fill"];
		cfg.imageProperties.tintColor = UIColor.systemOrangeColor;
	}
	cell.contentConfiguration = cfg;
	return cell;
}

- (void)tableView:(UITableView *)tableView didSelectRowAtIndexPath:(NSIndexPath *)indexPath
{
	[tableView deselectRowAtIndexPath:indexPath animated:YES];
	NSInteger ls = [self logicalSection:indexPath.section];

	if (ls == 0 && indexPath.row == 0) {
		[self.navigationController pushViewController:[[AnnibalePowerHudViewController alloc] init] animated:YES];
	} else if (ls == 0 && indexPath.row == 1) {
		[self.navigationController pushViewController:[[AnnibaleIslandViewController alloc] init] animated:YES];
	} else if (ls == 0 && indexPath.row == 2) {
		[self.navigationController pushViewController:[[AnnibaleFODViewController alloc] init] animated:YES];
	} else if (ls == 1 && indexPath.row == 0) {
		[self.navigationController pushViewController:
		    [[AnnibaleCatalogSectionViewController alloc] initWithGroup:ANN_GROUP_GENERAL title:@"常规硬件与系统特性"]
		    animated:YES];
	} else if (ls == 1 && indexPath.row == 1) {
		[self.navigationController pushViewController:[[AnnibaleDiagViewController alloc] init] animated:YES];
	} else if (ls == 2) {
		[self.navigationController pushViewController:
		    [[AnnibaleCatalogSectionViewController alloc] initWithGroup:ANN_GROUP_DEVELOPER title:@"开发者与实验选项"]
		    animated:YES];
	} else if (ls == 3) {
		[self confirmResetAll];
	}
}

@end

#pragma mark - Scene & App Delegates

@interface AnnibaleControlSceneDelegate : UIResponder <UIWindowSceneDelegate>
@property (nonatomic, strong) UIWindow *window;
@end

@implementation AnnibaleControlSceneDelegate

- (void)scene:(UIScene *)scene willConnectToSession:(__unused UISceneSession *)session
    options:(__unused UISceneConnectionOptions *)options
{
	UINavigationController *nav = [[UINavigationController alloc]
	    initWithRootViewController:[[AnnibaleHomeViewController alloc] init]];
	nav.navigationBar.prefersLargeTitles = YES;
	self.window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene *)scene];
	self.window.rootViewController = nav;
	[self.window makeKeyAndVisible];
}

@end

@interface AnnibaleControlAppDelegate : UIResponder <UIApplicationDelegate>
@end

@implementation AnnibaleControlAppDelegate
@end

int
main(int argc, char **argv)
{
	@autoreleasepool {
		return UIApplicationMain(argc, argv, nil, NSStringFromClass([AnnibaleControlAppDelegate class]));
	}
}
