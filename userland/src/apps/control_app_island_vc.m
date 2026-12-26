/*
 * control_app_island_vc.m - Dynamic Island / punch-hole black mask geometry editor
 * with live proportional top-bezel preview, fine sliders/steppers, one-tap Center
 * & Reset to K90 Factory Defaults, and display frame pacing controls.
 */
#import "control_app_client.h"

@interface AnnibaleIslandPreviewView : UIView
@property (nonatomic, assign) struct ann_island_rect rect;
- (void)updateLayout;
@end

@implementation AnnibaleIslandPreviewView {
	UIView *_screenCard;
	UIView *_factoryOutline;
	UIView *_pillView;
	UILabel *_timeLabel;
	UIImageView *_statusIcons;
	UILabel *_coordsLabel;
}

- (instancetype)initWithFrame:(CGRect)frame
{
	self = [super initWithFrame:frame];
	if (self != nil) {
		_screenCard = [[UIView alloc] init];
		_screenCard.backgroundColor = [UIColor colorWithRed:0.13 green:0.19 blue:0.31 alpha:1.0];
		_screenCard.layer.cornerRadius = 26.0;
		_screenCard.layer.cornerCurve = kCACornerCurveContinuous;
		_screenCard.layer.borderWidth = 2.0;
		_screenCard.layer.borderColor = [UIColor colorWithWhite:0.35 alpha:0.6].CGColor;
		_screenCard.clipsToBounds = YES;
		[self addSubview:_screenCard];

		_timeLabel = [[UILabel alloc] init];
		_timeLabel.text = @"9:41";
		_timeLabel.textColor = UIColor.whiteColor;
		_timeLabel.font = [UIFont systemFontOfSize:14 weight:UIFontWeightSemibold];
		[_screenCard addSubview:_timeLabel];

		_statusIcons = [[UIImageView alloc] initWithImage:[UIImage systemImageNamed:@"wifi"]];
		_statusIcons.tintColor = UIColor.whiteColor;
		_statusIcons.contentMode = UIViewContentModeScaleAspectFit;
		[_screenCard addSubview:_statusIcons];

		/* Subtle dashed outline showing K90 factory position for visual reference. */
		_factoryOutline = [[UIView alloc] init];
		_factoryOutline.backgroundColor = UIColor.clearColor;
		_factoryOutline.layer.borderWidth = 1.0;
		_factoryOutline.layer.borderColor = [UIColor colorWithWhite:1.0 alpha:0.28].CGColor;
		[_screenCard addSubview:_factoryOutline];

		_pillView = [[UIView alloc] init];
		_pillView.backgroundColor = UIColor.blackColor;
		_pillView.layer.borderWidth = 0.5;
		_pillView.layer.borderColor = [UIColor colorWithWhite:1.0 alpha:0.22].CGColor;
		[_screenCard addSubview:_pillView];

		_coordsLabel = [[UILabel alloc] init];
		_coordsLabel.textColor = UIColor.secondaryLabelColor;
		_coordsLabel.font = [UIFont monospacedDigitSystemFontOfSize:12 weight:UIFontWeightMedium];
		_coordsLabel.textAlignment = NSTextAlignmentCenter;
		[self addSubview:_coordsLabel];
	}
	return self;
}

- (void)layoutSubviews
{
	[super layoutSubviews];
	[self updateLayout];
}

- (void)updateLayout
{
	CGFloat w = self.bounds.size.width;
	CGFloat cardW = MIN(w - 40.0, 340.0);
	if (cardW < 180.0) cardW = 180.0;
	CGFloat cardH = 148.0;
	CGFloat cardX = (w - cardW) * 0.5;
	_screenCard.frame = CGRectMake(cardX, 10.0, cardW, cardH);

	CGFloat scale = cardW / (CGFloat)ANN_ISLAND_DISPLAY_W;
	_timeLabel.frame = CGRectMake(20.0, 12.0, 50.0, 20.0);
	_statusIcons.frame = CGRectMake(cardW - 44.0, 13.0, 22.0, 18.0);

	/* K90 factory reference rectangle. */
	CGRect defFrame = CGRectMake(
	    (CGFloat)ANN_ISLAND_DEF_X * scale,
	    (CGFloat)ANN_ISLAND_DEF_Y * scale,
	    (CGFloat)ANN_ISLAND_DEF_W * scale,
	    (CGFloat)ANN_ISLAND_DEF_H * scale);
	_factoryOutline.frame = defFrame;
	_factoryOutline.layer.cornerRadius = MIN(defFrame.size.width, defFrame.size.height) * 0.5;

	CGRect curFrame = CGRectMake(
	    (CGFloat)_rect.x * scale,
	    (CGFloat)_rect.y * scale,
	    (CGFloat)_rect.w * scale,
	    (CGFloat)_rect.h * scale);
	_pillView.frame = curFrame;
	CGFloat maxR = MIN(curFrame.size.width, curFrame.size.height) * 0.5;
	CGFloat scaledR = (CGFloat)_rect.r * scale;
	_pillView.layer.cornerRadius = MIN(scaledR, maxR);
	_pillView.hidden = (_rect.enabled == 0);

	_coordsLabel.frame = CGRectMake(16.0, CGRectGetMaxY(_screenCard.frame) + 8.0, w - 32.0, 18.0);
	if (_rect.enabled) {
		_coordsLabel.text = [NSString stringWithFormat:@"位置 (%d, %d) · 尺寸 %d × %d · 圆角 %d",
		    _rect.x, _rect.y, _rect.w, _rect.h, _rect.r];
	} else {
		_coordsLabel.text = @"灵动岛黑条遮罩已关闭（显示完整原始画面）";
	}
}

@end

enum island_geom_row {
	ISLAND_ROW_X = 0,
	ISLAND_ROW_Y = 1,
	ISLAND_ROW_W = 2,
	ISLAND_ROW_H = 3,
	ISLAND_ROW_R = 4,
	ISLAND_ROW_COUNT = 5,
};

@implementation AnnibaleIslandViewController {
	struct ann_island_rect _rect;
	AnnibaleIslandPreviewView *_preview;
	UISlider *_sliders[ISLAND_ROW_COUNT];
	UIStepper *_steppers[ISLAND_ROW_COUNT];
	UILabel *_valLabels[ISLAND_ROW_COUNT];
}

- (instancetype)init
{
	return [super initWithStyle:UITableViewStyleInsetGrouped];
}

- (void)viewDidLoad
{
	[super viewDidLoad];
	self.title = @"灵动岛与显示";
	self.navigationItem.largeTitleDisplayMode = UINavigationItemLargeTitleDisplayModeNever;
	_rect = [AnnibaleSettingsClient sharedClient].currentIsland;
	[self buildHeaderPreview];
}

- (void)viewWillAppear:(BOOL)animated
{
	[super viewWillAppear:animated];
	_rect = [AnnibaleSettingsClient sharedClient].currentIsland;
	_preview.rect = _rect;
	[_preview updateLayout];
	[self.tableView reloadData];
}

- (void)buildHeaderPreview
{
	_preview = [[AnnibaleIslandPreviewView alloc] initWithFrame:CGRectMake(0, 0, self.view.bounds.size.width, 186)];
	_preview.rect = _rect;
	self.tableView.tableHeaderView = _preview;
	[_preview updateLayout];
}

- (void)syncGeometryControls
{
	ann_island_rect_normalize(&_rect);
	_preview.rect = _rect;
	[_preview updateLayout];

	int32_t maxX = ANN_ISLAND_DISPLAY_W - _rect.w;
	int32_t maxY = ANN_ISLAND_MAX_BOTTOM - _rect.h;
	if (maxY > ANN_ISLAND_MAX_Y) maxY = ANN_ISLAND_MAX_Y;
	int32_t minSide = _rect.w < _rect.h ? _rect.w : _rect.h;
	int32_t maxR = (minSide + 1) / 2;

	const int32_t mins[ISLAND_ROW_COUNT] = { 0, 0, ANN_ISLAND_MIN_W, ANN_ISLAND_MIN_H, 0 };
	const int32_t maxs[ISLAND_ROW_COUNT] = { maxX, maxY, ANN_ISLAND_MAX_W, ANN_ISLAND_MAX_H, maxR };
	const int32_t vals[ISLAND_ROW_COUNT] = { _rect.x, _rect.y, _rect.w, _rect.h, _rect.r };

	for (int i = 0; i < ISLAND_ROW_COUNT; i++) {
		if (_sliders[i] != nil) {
			_sliders[i].minimumValue = (float)mins[i];
			_sliders[i].maximumValue = (float)maxs[i];
			_sliders[i].value = (float)vals[i];
			_sliders[i].enabled = (_rect.enabled != 0);
		}
		if (_steppers[i] != nil) {
			_steppers[i].minimumValue = (double)mins[i];
			_steppers[i].maximumValue = (double)maxs[i];
			_steppers[i].value = (double)vals[i];
			_steppers[i].enabled = (_rect.enabled != 0);
		}
		if (_valLabels[i] != nil) {
			_valLabels[i].text = [NSString stringWithFormat:@"%d px", vals[i]];
		}
	}
}

- (void)commitIsland
{
	struct ann_island_rect snap = _rect;
	[[AnnibaleSettingsClient sharedClient] setIsland:snap completion:^(BOOL ok, BOOL applied, BOOL reboot, NSString *msg) {
		(void)applied;
		(void)reboot;
		if (!ok && msg.length > 0) {
			UIAlertController *ac = [UIAlertController alertControllerWithTitle:@"无法应用遮罩设置"
			    message:msg preferredStyle:UIAlertControllerStyleAlert];
			[ac addAction:[UIAlertAction actionWithTitle:@"好" style:UIAlertActionStyleDefault handler:nil]];
			[self presentViewController:ac animated:YES completion:nil];
		}
	}];
}

- (void)enableSwitchChanged:(UISwitch *)sw
{
	_rect.enabled = sw.isOn ? 1 : 0;
	[self syncGeometryControls];
	[self commitIsland];
}

- (void)applyRow:(int)row value:(int32_t)val commit:(BOOL)commit
{
	switch (row) {
	case ISLAND_ROW_X: _rect.x = val; break;
	case ISLAND_ROW_Y: _rect.y = val; break;
	case ISLAND_ROW_W: _rect.w = val; break;
	case ISLAND_ROW_H: _rect.h = val; break;
	case ISLAND_ROW_R: _rect.r = val; break;
	default: return;
	}
	[self syncGeometryControls];
	if (commit) {
		[self commitIsland];
	}
}

- (void)geomSliderChanged:(UISlider *)slider
{
	[self applyRow:(int)slider.tag value:(int32_t)lroundf(slider.value) commit:NO];
}

- (void)geomSliderEnded:(__unused UISlider *)slider
{
	[self commitIsland];
}

- (void)geomStepperChanged:(UIStepper *)stepper
{
	[self applyRow:(int)stepper.tag value:(int32_t)lround(stepper.value) commit:YES];
}

- (void)fbStillChanged:(UISegmentedControl *)seg
{
	int32_t v = (int32_t)seg.selectedSegmentIndex;
	[[AnnibaleSettingsClient sharedClient] setSettingID:ANN_SET_FB_STILL value:v completion:nil];
}

- (void)displayBoolChanged:(UISwitch *)sw
{
	enum ann_setting_id sid = (enum ann_setting_id)sw.tag;
	[[AnnibaleSettingsClient sharedClient] setSettingID:sid value:(sw.isOn ? 1 : 0) completion:nil];
}

#pragma mark - UITableViewDataSource

- (NSInteger)numberOfSectionsInTableView:(__unused UITableView *)tableView
{
	return 4;
}

- (NSString *)tableView:(__unused UITableView *)tableView titleForHeaderInSection:(NSInteger)section
{
	switch (section) {
	case 0: return @"灵动岛挖孔遮罩";
	case 1: return @"位置与尺寸（逻辑显示像素）";
	case 2: return @"快捷操作";
	case 3: return @"显示刷新与时序";
	default: return nil;
	}
}

- (NSString *)tableView:(__unused UITableView *)tableView titleForFooterInSection:(NSInteger)section
{
	if (section == 1) {
		return @"K90 出厂默认：X 415，Y 44，宽 376，高 107，圆角 54。虚线框标示出厂位置。";
	}
	return nil;
}

- (NSInteger)tableView:(__unused UITableView *)tableView numberOfRowsInSection:(NSInteger)section
{
	switch (section) {
	case 0: return 1;
	case 1: return ISLAND_ROW_COUNT;
	case 2: return 2;
	case 3: return 3;
	default: return 0;
	}
}

- (UITableViewCell *)makeGeomCellForRow:(int)row
{
	static NSString *const titles[ISLAND_ROW_COUNT] = {
		@"水平位置 X", @"垂直位置 Y", @"宽度 W", @"高度 H", @"圆角半径 R"
	};
	UITableViewCell *cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleDefault reuseIdentifier:nil];
	cell.selectionStyle = UITableViewCellSelectionStyleNone;

	UILabel *title = [[UILabel alloc] init];
	title.text = titles[row];
	title.font = [UIFont preferredFontForTextStyle:UIFontTextStyleBody];

	UILabel *val = [[UILabel alloc] init];
	val.textColor = UIColor.secondaryLabelColor;
	val.font = [UIFont monospacedDigitSystemFontOfSize:14 weight:UIFontWeightMedium];
	_valLabels[row] = val;

	UIStepper *stepper = [[UIStepper alloc] init];
	stepper.tag = row;
	stepper.stepValue = 1.0;
	[stepper addTarget:self action:@selector(geomStepperChanged:) forControlEvents:UIControlEventValueChanged];
	_steppers[row] = stepper;

	UIStackView *right = [[UIStackView alloc] initWithArrangedSubviews:@[val, stepper]];
	right.axis = UILayoutConstraintAxisHorizontal;
	right.spacing = 10;
	right.alignment = UIStackViewAlignmentCenter;

	UIStackView *top = [[UIStackView alloc] initWithArrangedSubviews:@[title, right]];
	top.axis = UILayoutConstraintAxisHorizontal;
	top.distribution = UIStackViewDistributionEqualSpacing;
	top.alignment = UIStackViewAlignmentCenter;

	UISlider *slider = [[UISlider alloc] init];
	slider.tag = row;
	[slider addTarget:self action:@selector(geomSliderChanged:) forControlEvents:UIControlEventValueChanged];
	[slider addTarget:self action:@selector(geomSliderEnded:)
	    forControlEvents:UIControlEventTouchUpInside | UIControlEventTouchUpOutside | UIControlEventTouchCancel];
	_sliders[row] = slider;

	UIStackView *stack = [[UIStackView alloc] initWithArrangedSubviews:@[top, slider]];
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

	[self syncGeometryControls];
	return cell;
}

- (UITableViewCell *)tableView:(__unused UITableView *)tableView cellForRowAtIndexPath:(NSIndexPath *)indexPath
{
	AnnibaleSettingsClient *client = [AnnibaleSettingsClient sharedClient];

	if (indexPath.section == 0) {
		UITableViewCell *cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleSubtitle reuseIdentifier:nil];
		cell.selectionStyle = UITableViewCellSelectionStyleNone;
		UIListContentConfiguration *cfg = [cell defaultContentConfiguration];
		cfg.text = @"启用灵动岛黑条遮罩";
		cfg.secondaryText = @"关闭后不叠加静态黑条，仅由应用自行绘制";
		cfg.secondaryTextProperties.color = UIColor.secondaryLabelColor;
		cell.contentConfiguration = cfg;
		UISwitch *sw = [[UISwitch alloc] init];
		sw.on = (_rect.enabled != 0);
		[sw addTarget:self action:@selector(enableSwitchChanged:) forControlEvents:UIControlEventValueChanged];
		cell.accessoryView = sw;
		return cell;
	}
	if (indexPath.section == 1) {
		return [self makeGeomCellForRow:(int)indexPath.row];
	}
	if (indexPath.section == 2) {
		UITableViewCell *cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleDefault reuseIdentifier:nil];
		UIListContentConfiguration *cfg = [cell defaultContentConfiguration];
		if (indexPath.row == 0) {
			cfg.text = @"水平居中对齐";
			cfg.image = [UIImage systemImageNamed:@"align.horizontal.center"];
			cfg.imageProperties.tintColor = UIColor.systemBlueColor;
			cfg.textProperties.color = UIColor.systemBlueColor;
		} else {
			cfg.text = @"恢复 K90 出厂默认";
			cfg.image = [UIImage systemImageNamed:@"arrow.counterclockwise"];
			cfg.imageProperties.tintColor = UIColor.systemRedColor;
			cfg.textProperties.color = UIColor.systemRedColor;
		}
		cell.contentConfiguration = cfg;
		return cell;
	}

	if (indexPath.row == 0) {
		UITableViewCell *cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleDefault reuseIdentifier:nil];
		cell.selectionStyle = UITableViewCellSelectionStyleNone;
		UILabel *t = [[UILabel alloc] init];
		t.text = @"静止画面节能";
		t.font = [UIFont preferredFontForTextStyle:UIFontTextStyleBody];
		UISegmentedControl *seg = [[UISegmentedControl alloc] initWithItems:@[@"关闭", @"暂停送帧", @"降 60 Hz"]];
		int32_t v = [client valueForID:ANN_SET_FB_STILL];
		seg.selectedSegmentIndex = (v >= 0 && v <= 2) ? v : 0;
		[seg addTarget:self action:@selector(fbStillChanged:) forControlEvents:UIControlEventValueChanged];
		UIStackView *stack = [[UIStackView alloc] initWithArrangedSubviews:@[t, seg]];
		stack.axis = UILayoutConstraintAxisVertical;
		stack.spacing = 8;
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

	enum ann_setting_id sid = (indexPath.row == 1) ? ANN_SET_FB_FRAMEINFO : ANN_SET_FB_FRAMEINFO_HOLD;
	const struct ann_setting_desc *d = ann_settings_desc(sid);
	UITableViewCell *cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleSubtitle reuseIdentifier:nil];
	cell.selectionStyle = UITableViewCellSelectionStyleNone;
	UIListContentConfiguration *cfg = [cell defaultContentConfiguration];
	cfg.text = [NSString stringWithUTF8String:d->title];
	cfg.secondaryText = [NSString stringWithUTF8String:d->subtitle];
	cfg.secondaryTextProperties.color = UIColor.secondaryLabelColor;
	cell.contentConfiguration = cfg;
	UISwitch *sw = [[UISwitch alloc] init];
	sw.tag = (NSInteger)sid;
	sw.on = ([client valueForID:sid] != 0);
	[sw addTarget:self action:@selector(displayBoolChanged:) forControlEvents:UIControlEventValueChanged];
	cell.accessoryView = sw;
	return cell;
}

- (void)tableView:(UITableView *)tableView didSelectRowAtIndexPath:(NSIndexPath *)indexPath
{
	[tableView deselectRowAtIndexPath:indexPath animated:YES];
	if (indexPath.section != 2) {
		return;
	}
	if (indexPath.row == 0) {
		_rect.x = (ANN_ISLAND_DISPLAY_W - _rect.w) / 2;
		[self syncGeometryControls];
		[self commitIsland];
	} else {
		_rect.enabled = ANN_ISLAND_DEF_ENABLED;
		_rect.x = ANN_ISLAND_DEF_X;
		_rect.y = ANN_ISLAND_DEF_Y;
		_rect.w = ANN_ISLAND_DEF_W;
		_rect.h = ANN_ISLAND_DEF_H;
		_rect.r = ANN_ISLAND_DEF_R;
		[self syncGeometryControls];
		[self commitIsland];
		[tableView reloadSections:[NSIndexSet indexSetWithIndex:0] withRowAnimation:UITableViewRowAnimationNone];
	}
}

@end
