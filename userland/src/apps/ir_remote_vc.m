/*
 * Remote control screen for AnnibaleRemote: adapts layout to TV/STB/Projector, Audio, Fan,
 * and stateful Air Conditioner presets, sending frames through /dev/annibale-ir.
 */
#import "ir_app_common.h"

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <sys/ioctl.h>
#include <unistd.h>

static NSString *const kKeyTitles[IR_KEYS] = {
	@"电源", @"上", @"下", @"左", @"右", @"确定", @"返回", @"主页", @"菜单", @"音量加", @"音量减",
	@"静音", @"信号源", @"设置", @"频道加", @"频道减",
	@"0", @"1", @"2", @"3", @"4", @"5", @"6", @"7", @"8", @"9",
	@"风速", @"摇头", @"模式", @"定时",
};

static NSString *const kKeySymbols[IR_KEYS] = {
	[IR_POWER] = @"power",
	[IR_UP] = @"chevron.up",
	[IR_DOWN] = @"chevron.down",
	[IR_LEFT] = @"chevron.left",
	[IR_RIGHT] = @"chevron.right",
	[IR_BACK] = @"arrow.uturn.backward",
	[IR_HOME] = @"house",
	[IR_MENU] = @"line.3.horizontal",
	[IR_VOLUME_UP] = @"speaker.plus",
	[IR_VOLUME_DOWN] = @"speaker.minus",
	[IR_MUTE] = @"speaker.slash",
	[IR_SOURCE] = @"rectangle.on.rectangle",
	[IR_SETTINGS] = @"gearshape",
	[IR_CHANNEL_UP] = @"plus",
	[IR_CHANNEL_DOWN] = @"minus",
	[IR_SPEED] = @"wind",
	[IR_SWING] = @"arrow.left.and.right",
	[IR_MODE] = @"leaf",
	[IR_TIMER] = @"timer",
};

@implementation IRRemoteViewController {
	IRSavedDevice *_device;
	const struct ir_brand *_brand;
	UISegmentedControl *_presetControl;
	UILabel *_result;
	NSMutableArray<UIButton *> *_keys;
	UIImpactFeedbackGenerator *_impact;
	dispatch_queue_t _queue;
	int _file;
	atomic_uint _press;
	BOOL _rc5Toggle;

	/* AC-specific controls */
	UILabel *_acPowerBadge;
	UILabel *_acTempLabel;
	UILabel *_acDetailLabel;
	UIButton *_acPowerButton;
	UIButton *_acTempDownButton;
	UIButton *_acTempUpButton;
	UISegmentedControl *_acModeControl;
	UISegmentedControl *_acFanControl;
	UIButton *_acSwingButton;
}

- (instancetype)initWithDevice:(IRSavedDevice *)device
{
	self = [super initWithNibName:nil bundle:nil];
	if (self != nil) {
		_device = device;
		_brand = [device brand];
		_file = -1;
	}
	return self;
}

- (void)dealloc
{
	if (_file >= 0) {
		close(_file);
		_file = -1;
	}
}

- (UIStackView *)stack:(NSArray<UIView *> *)views axis:(UILayoutConstraintAxis)axis spacing:(CGFloat)spacing
{
	UIStackView *stack = [[UIStackView alloc] initWithArrangedSubviews:views];

	stack.axis = axis;
	stack.spacing = spacing;
	stack.distribution = UIStackViewDistributionFillEqually;
	return stack;
}

- (UIStackView *)row:(NSArray<UIView *> *)views
{
	return [self stack:views axis:UILayoutConstraintAxisHorizontal spacing:8];
}

- (UIButton *)makeKeyButton:(enum ir_key)key
                      title:(nullable NSString *)overrideTitle
                     symbol:(nullable NSString *)overrideSymbol
                  showTitle:(BOOL)showTitle
{
	UIButtonConfiguration *look = key == IR_POWER ? [UIButtonConfiguration filledButtonConfiguration] :
	    [UIButtonConfiguration grayButtonConfiguration];
	NSString *symbolName = overrideSymbol ?: kKeySymbols[key];
	NSString *title = overrideTitle ?: kKeyTitles[key];
	UIButton *button;

	if (symbolName != nil) {
		look.image = [UIImage systemImageNamed:symbolName];
	}
	if (showTitle || symbolName == nil) {
		look.title = title;
		if (symbolName != nil) {
			look.imagePadding = 6;
		}
	}
	look.cornerStyle = UIButtonConfigurationCornerStyleLarge;
	button = [UIButton buttonWithConfiguration:look primaryAction:nil];
	button.tag = key;
	[self colorButton:button pressed:NO];
	button.accessibilityLabel = title;
	[button addTarget:self action:@selector(keyDown:) forControlEvents:UIControlEventTouchDown];
	[button addTarget:self action:@selector(keyUp:)
	    forControlEvents:UIControlEventTouchUpInside | UIControlEventTouchDragExit | UIControlEventTouchCancel];
	[_keys addObject:button];
	return button;
}

- (UIButton *)key:(enum ir_key)key
{
	return [self makeKeyButton:key title:nil symbol:nil showTitle:NO];
}

- (void)colorButton:(UIButton *)button pressed:(BOOL)pressed
{
	UIButtonConfiguration *look = button.configuration;
	BOOL power = button.tag == IR_POWER;

	if (pressed) {
		look.baseBackgroundColor = power ? [UIColor colorWithRed:0.55 green:0 blue:0 alpha:1] : UIColor.systemBlueColor;
	} else {
		look.baseBackgroundColor = power ? UIColor.systemRedColor : UIColor.secondarySystemFillColor;
	}
	look.baseForegroundColor = pressed || power ? UIColor.whiteColor : UIColor.labelColor;
	button.configuration = look;
}

- (void)viewDidLoad
{
	UILayoutGuide *safe = self.view.safeAreaLayoutGuide;
	UIScrollView *scroll = [[UIScrollView alloc] init];
	NSMutableArray<UIView *> *sections = [NSMutableArray array];
	UIStackView *rootStack;

	[super viewDidLoad];
	self.view.backgroundColor = UIColor.systemBackgroundColor;
	self.title = _device.name;
	self.navigationItem.largeTitleDisplayMode = UINavigationItemLargeTitleDisplayModeNever;

	_keys = [NSMutableArray array];
	_queue = dispatch_queue_create("com.annibale.irremote.send", DISPATCH_QUEUE_SERIAL);
	_impact = [UIImpactFeedbackGenerator feedbackGeneratorWithStyle:UIImpactFeedbackStyleMedium forView:self.view];

	if (_brand == NULL) {
		return;
	}

	if (_brand->preset_count > 1) {
		NSMutableArray<NSString *> *labels = [NSMutableArray arrayWithCapacity:_brand->preset_count];
		for (unsigned i = 0; i < _brand->preset_count; i++) {
			const char *lbl = _brand->is_ac ? ir_ac_preset_for(_brand, i)->label : ir_preset_for(_brand, i)->label;
			[labels addObject:[NSString stringWithUTF8String:lbl]];
		}
		_presetControl = [[UISegmentedControl alloc] initWithItems:labels];
		_presetControl.selectedSegmentIndex = (NSInteger)MIN(_device.presetIndex, (NSUInteger)(_brand->preset_count - 1));
		_presetControl.accessibilityLabel = @"编码方案";
		[_presetControl addTarget:self action:@selector(presetChanged) forControlEvents:UIControlEventValueChanged];
		[sections addObject:_presetControl];
	}

	if (_brand->is_ac) {
		[self buildACUI:sections];
	} else if (_brand->category == IR_CAT_FAN) {
		[self buildFanUI:sections];
	} else {
		[self buildMediaUI:sections];
	}

	_result = [[UILabel alloc] init];
	_result.font = [UIFont preferredFontForTextStyle:UIFontTextStyleFootnote];
	_result.textColor = UIColor.secondaryLabelColor;
	_result.textAlignment = NSTextAlignmentCenter;
	_result.numberOfLines = 2;
	_result.text = @" ";
	[sections addObject:_result];

	rootStack = [[UIStackView alloc] initWithArrangedSubviews:sections];
	rootStack.axis = UILayoutConstraintAxisVertical;
	rootStack.spacing = 16;
	rootStack.translatesAutoresizingMaskIntoConstraints = NO;

	scroll.translatesAutoresizingMaskIntoConstraints = NO;
	scroll.alwaysBounceVertical = YES;
	scroll.delaysContentTouches = NO;
	[scroll addSubview:rootStack];
	[self.view addSubview:scroll];

	[NSLayoutConstraint activateConstraints:@[
		[scroll.topAnchor constraintEqualToAnchor:safe.topAnchor],
		[scroll.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor],
		[scroll.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor],
		[scroll.bottomAnchor constraintEqualToAnchor:safe.bottomAnchor],
		[rootStack.topAnchor constraintEqualToAnchor:scroll.contentLayoutGuide.topAnchor constant:12],
		[rootStack.leadingAnchor constraintEqualToAnchor:scroll.frameLayoutGuide.leadingAnchor constant:20],
		[rootStack.trailingAnchor constraintEqualToAnchor:scroll.frameLayoutGuide.trailingAnchor constant:-20],
		[rootStack.bottomAnchor constraintEqualToAnchor:scroll.contentLayoutGuide.bottomAnchor constant:-16],
	]];

	if (_brand->is_ac) {
		[self refreshACUI];
	} else {
		[self refreshButtonEnabledState];
	}
}

- (void)viewDidAppear:(BOOL)animated
{
	[super viewDidAppear:animated];
	[_impact prepare];
}

- (void)viewWillDisappear:(BOOL)animated
{
	[super viewWillDisappear:animated];
	atomic_fetch_add(&_press, 1);
}

#pragma mark - Media / TV / STB / Projector / Audio Layout

- (void)buildMediaUI:(NSMutableArray<UIView *> *)sections
{
	BOOL hasSource = ir_brand_has_key_any(_brand, IR_SOURCE);
	BOOL hasMute = ir_brand_has_key_any(_brand, IR_MUTE);
	BOOL hasDpad = ir_brand_has_key_any(_brand, IR_UP) || ir_brand_has_key_any(_brand, IR_DOWN);
	BOOL hasVol = ir_brand_has_key_any(_brand, IR_VOLUME_UP) || ir_brand_has_key_any(_brand, IR_VOLUME_DOWN);
	BOOL hasCh = ir_brand_has_key_any(_brand, IR_CHANNEL_UP) || ir_brand_has_key_any(_brand, IR_CHANNEL_DOWN);
	BOOL hasDigits = NO;

	for (enum ir_key k = IR_0; k <= IR_9; k++) {
		if (ir_brand_has_key_any(_brand, k)) {
			hasDigits = YES;
			break;
		}
	}

	/* Top row: Power + optional Source / Mute */
	NSMutableArray<UIView *> *topButtons = [NSMutableArray arrayWithObject:[self key:IR_POWER]];
	if (hasSource) {
		[topButtons addObject:[self key:IR_SOURCE]];
	}
	if (hasMute) {
		[topButtons addObject:[self key:IR_MUTE]];
	}
	UIStackView *top = [self row:topButtons];
	[top.heightAnchor constraintEqualToConstant:52].active = YES;
	[sections addObject:top];

	if (hasDpad) {
		/* Classic 3-column remote: Volume | D-pad | Channel (or spacer to keep D-pad centered) */
		NSMutableArray<UIView *> *midCols = [NSMutableArray array];
		UIStackView *arrows = [self stack:@[
			[self row:@[[UIView new], [self key:IR_UP], [UIView new]]],
			[self row:@[[self key:IR_LEFT], [self key:IR_OK], [self key:IR_RIGHT]]],
			[self row:@[[UIView new], [self key:IR_DOWN], [UIView new]]],
		] axis:UILayoutConstraintAxisVertical spacing:8];

		if (hasVol) {
			UIStackView *vol = [self stack:@[[self key:IR_VOLUME_UP], [self key:IR_VOLUME_DOWN]]
			    axis:UILayoutConstraintAxisVertical spacing:8];
			[vol.widthAnchor constraintEqualToConstant:60].active = YES;
			[midCols addObject:vol];
		} else if (hasCh) {
			UIView *spacer = [UIView new];
			[spacer.widthAnchor constraintEqualToConstant:60].active = YES;
			[midCols addObject:spacer];
		}

		[midCols addObject:arrows];

		if (hasCh) {
			UIStackView *ch = [self stack:@[[self key:IR_CHANNEL_UP], [self key:IR_CHANNEL_DOWN]]
			    axis:UILayoutConstraintAxisVertical spacing:8];
			[ch.widthAnchor constraintEqualToConstant:60].active = YES;
			[midCols addObject:ch];
		} else if (hasVol) {
			UIView *spacer = [UIView new];
			[spacer.widthAnchor constraintEqualToConstant:60].active = YES;
			[midCols addObject:spacer];
		}

		UIStackView *middle = [[UIStackView alloc] initWithArrangedSubviews:midCols];
		middle.axis = UILayoutConstraintAxisHorizontal;
		middle.distribution = UIStackViewDistributionFill;
		middle.spacing = 16;
		[middle.heightAnchor constraintEqualToConstant:192].active = YES;
		[sections addObject:middle];
	} else {
		/* Compact Audio layout: large Volume bar + optional playback track row */
		if (hasVol) {
			UIStackView *volRow = [self row:@[
				[self makeKeyButton:IR_VOLUME_DOWN title:@"音量减" symbol:@"speaker.minus" showTitle:YES],
				[self makeKeyButton:IR_VOLUME_UP title:@"音量加" symbol:@"speaker.plus" showTitle:YES],
			]];
			[volRow.heightAnchor constraintEqualToConstant:64].active = YES;
			[sections addObject:volRow];
		}
		if (ir_brand_has_key_any(_brand, IR_LEFT) || ir_brand_has_key_any(_brand, IR_OK) ||
		    ir_brand_has_key_any(_brand, IR_RIGHT)) {
			NSMutableArray<UIView *> *trackBtns = [NSMutableArray array];
			if (ir_brand_has_key_any(_brand, IR_LEFT)) {
				[trackBtns addObject:[self makeKeyButton:IR_LEFT title:@"上一曲" symbol:@"backward.end" showTitle:NO]];
			}
			if (ir_brand_has_key_any(_brand, IR_OK)) {
				[trackBtns addObject:[self makeKeyButton:IR_OK title:@"播放" symbol:@"playpause" showTitle:NO]];
			}
			if (ir_brand_has_key_any(_brand, IR_RIGHT)) {
				[trackBtns addObject:[self makeKeyButton:IR_RIGHT title:@"下一曲" symbol:@"forward.end" showTitle:NO]];
			}
			UIStackView *trackRow = [self row:trackBtns];
			[trackRow.heightAnchor constraintEqualToConstant:56].active = YES;
			[sections addObject:trackRow];
		}
	}

	/* Navigation row: only show keys supported by this brand */
	enum ir_key navCandidates[4] = { IR_BACK, IR_HOME, IR_MENU, IR_SETTINGS };
	NSMutableArray<UIView *> *navButtons = [NSMutableArray array];
	for (int i = 0; i < 4; i++) {
		if (ir_brand_has_key_any(_brand, navCandidates[i])) {
			[navButtons addObject:[self key:navCandidates[i]]];
		}
	}
	if (navButtons.count > 0) {
		UIStackView *nav = [self row:navButtons];
		[nav.heightAnchor constraintEqualToConstant:52].active = YES;
		[sections addObject:nav];
	}

	/* Channel row for devices without D-pad (e.g. Philips RC5 classic TV) */
	if (!hasDpad && hasCh) {
		UIStackView *chRow = [self row:@[
			[self makeKeyButton:IR_CHANNEL_DOWN title:@"频道减" symbol:@"minus" showTitle:YES],
			[self makeKeyButton:IR_CHANNEL_UP title:@"频道加" symbol:@"plus" showTitle:YES],
		]];
		[chRow.heightAnchor constraintEqualToConstant:56].active = YES;
		[sections addObject:chRow];
	}

	/* Digits keypad: only show when brand has numeric keys */
	if (hasDigits) {
		UIStackView *digits = [self stack:@[
			[self row:@[[self key:IR_1], [self key:IR_2], [self key:IR_3]]],
			[self row:@[[self key:IR_4], [self key:IR_5], [self key:IR_6]]],
			[self row:@[[self key:IR_7], [self key:IR_8], [self key:IR_9]]],
			[self row:@[[UIView new], [self key:IR_0], [UIView new]]],
		] axis:UILayoutConstraintAxisVertical spacing:8];
		[digits.heightAnchor constraintEqualToConstant:208].active = YES;
		[sections addObject:digits];
	}
}

#pragma mark - Fan Layout

- (void)buildFanUI:(NSMutableArray<UIView *> *)sections
{
	UIButton *powerBtn = [self makeKeyButton:IR_POWER title:@"开关" symbol:@"power" showTitle:YES];
	[powerBtn.heightAnchor constraintEqualToConstant:64].active = YES;
	[sections addObject:powerBtn];

	enum ir_key fanKeys[4] = { IR_SPEED, IR_SWING, IR_MODE, IR_TIMER };
	NSMutableArray<UIButton *> *active = [NSMutableArray array];
	for (int i = 0; i < 4; i++) {
		if (ir_brand_has_key_any(_brand, fanKeys[i])) {
			[active addObject:[self makeKeyButton:fanKeys[i] title:nil symbol:nil showTitle:YES]];
		}
	}
	for (NSUInteger i = 0; i < active.count; i += 2) {
		NSMutableArray<UIView *> *pair = [NSMutableArray arrayWithObject:active[i]];
		if (i + 1 < active.count) {
			[pair addObject:active[i + 1]];
		}
		UIStackView *r = [self row:pair];
		[r.heightAnchor constraintEqualToConstant:68].active = YES;
		[sections addObject:r];
	}
}

#pragma mark - Air Conditioner Layout

- (UIButton *)makeACButton:(NSString *)title symbol:(nullable NSString *)symbol action:(SEL)action
{
	UIButtonConfiguration *look = [UIButtonConfiguration grayButtonConfiguration];
	UIButton *button;

	look.cornerStyle = UIButtonConfigurationCornerStyleLarge;
	look.title = title;
	if (symbol != nil) {
		look.image = [UIImage systemImageNamed:symbol];
		look.imagePadding = 6;
	}
	look.baseBackgroundColor = UIColor.secondarySystemFillColor;
	look.baseForegroundColor = UIColor.labelColor;
	button = [UIButton buttonWithConfiguration:look primaryAction:nil];
	[button addTarget:self action:action forControlEvents:UIControlEventTouchUpInside];
	return button;
}

- (void)buildACUI:(NSMutableArray<UIView *> *)sections
{
	UIView *card = [[UIView alloc] init];
	card.backgroundColor = UIColor.secondarySystemBackgroundColor;
	card.layer.cornerRadius = 16;

	_acPowerBadge = [[UILabel alloc] init];
	_acPowerBadge.font = [UIFont preferredFontForTextStyle:UIFontTextStyleSubheadline];
	_acPowerBadge.textAlignment = NSTextAlignmentCenter;

	_acTempLabel = [[UILabel alloc] init];
	_acTempLabel.font = [UIFont monospacedDigitSystemFontOfSize:56 weight:UIFontWeightBold];
	_acTempLabel.textAlignment = NSTextAlignmentCenter;

	_acDetailLabel = [[UILabel alloc] init];
	_acDetailLabel.font = [UIFont preferredFontForTextStyle:UIFontTextStyleSubheadline];
	_acDetailLabel.textColor = UIColor.secondaryLabelColor;
	_acDetailLabel.textAlignment = NSTextAlignmentCenter;

	UIStackView *cardStack = [[UIStackView alloc] initWithArrangedSubviews:@[_acPowerBadge, _acTempLabel, _acDetailLabel]];
	cardStack.axis = UILayoutConstraintAxisVertical;
	cardStack.spacing = 6;
	cardStack.translatesAutoresizingMaskIntoConstraints = NO;
	[card addSubview:cardStack];
	[NSLayoutConstraint activateConstraints:@[
		[cardStack.topAnchor constraintEqualToAnchor:card.topAnchor constant:20],
		[cardStack.leadingAnchor constraintEqualToAnchor:card.leadingAnchor constant:16],
		[cardStack.trailingAnchor constraintEqualToAnchor:card.trailingAnchor constant:-16],
		[cardStack.bottomAnchor constraintEqualToAnchor:card.bottomAnchor constant:-20],
	]];
	[sections addObject:card];

	_acPowerButton = [self makeACButton:@"开关" symbol:@"power" action:@selector(acTogglePower)];
	_acTempDownButton = [self makeACButton:@"降温" symbol:@"minus" action:@selector(acTempDown)];
	_acTempUpButton = [self makeACButton:@"升温" symbol:@"plus" action:@selector(acTempUp)];
	UIStackView *primaryRow = [self row:@[_acPowerButton, _acTempDownButton, _acTempUpButton]];
	[primaryRow.heightAnchor constraintEqualToConstant:60].active = YES;
	[sections addObject:primaryRow];

	UILabel *modeHeader = [[UILabel alloc] init];
	modeHeader.text = @"模式";
	modeHeader.font = [UIFont preferredFontForTextStyle:UIFontTextStyleFootnote];
	modeHeader.textColor = UIColor.secondaryLabelColor;
	[sections addObject:modeHeader];

	_acModeControl = [[UISegmentedControl alloc] initWithItems:@[@"制冷", @"制热", @"除湿", @"送风", @"自动"]];
	[_acModeControl addTarget:self action:@selector(acModeChanged) forControlEvents:UIControlEventValueChanged];
	[_acModeControl.heightAnchor constraintEqualToConstant:38].active = YES;
	[sections addObject:_acModeControl];

	UILabel *fanHeader = [[UILabel alloc] init];
	fanHeader.text = @"风速";
	fanHeader.font = [UIFont preferredFontForTextStyle:UIFontTextStyleFootnote];
	fanHeader.textColor = UIColor.secondaryLabelColor;
	[sections addObject:fanHeader];

	_acFanControl = [[UISegmentedControl alloc] initWithItems:@[@"自动", @"低风", @"中风", @"高风"]];
	[_acFanControl addTarget:self action:@selector(acFanChanged) forControlEvents:UIControlEventValueChanged];
	[_acFanControl.heightAnchor constraintEqualToConstant:38].active = YES;
	[sections addObject:_acFanControl];

	_acSwingButton = [self makeACButton:@"扫风" symbol:@"arrow.up.and.down" action:@selector(acToggleSwing)];
	[_acSwingButton.heightAnchor constraintEqualToConstant:52].active = YES;
	[sections addObject:_acSwingButton];
}

- (enum ir_ac_proto)currentACProto
{
	const struct ir_ac_preset *p = ir_ac_preset_for(_brand, (unsigned)_device.presetIndex);

	return p != NULL ? p->proto : IR_AC_GREE_YAW1F;
}

- (void)refreshACUI
{
	enum ir_ac_proto proto = [self currentACProto];
	struct ir_ac_state st = _device.acState;
	uint8_t lo = ir_ac_min_temp(proto);
	uint8_t hi = ir_ac_max_temp(proto);
	BOOL coolixFixedFan = (proto == IR_AC_COOLIX && (st.mode == IR_AC_AUTO || st.mode == IR_AC_DRY));
	BOOL coolixFanOnly = (proto == IR_AC_COOLIX && st.mode == IR_AC_FAN);

	st.temp_c = ir_ac_clamp_temp(proto, st.temp_c);
	_device.acState = st;

	_acPowerBadge.text = st.power ? @"运行中" : @"已关机";
	_acPowerBadge.textColor = st.power ? UIColor.systemGreenColor : UIColor.secondaryLabelColor;

	if (!st.power) {
		_acTempLabel.text = [NSString stringWithFormat:@"%u°C", st.temp_c];
		_acTempLabel.textColor = UIColor.tertiaryLabelColor;
	} else if (coolixFanOnly) {
		_acTempLabel.text = @"送风";
		_acTempLabel.textColor = UIColor.labelColor;
	} else {
		_acTempLabel.text = [NSString stringWithFormat:@"%u°C", st.temp_c];
		_acTempLabel.textColor = UIColor.labelColor;
	}

	NSString *fanText = coolixFixedFan ? @"自动风" : IRACFanTitle(st.fan);
	_acDetailLabel.text = [NSString stringWithFormat:@"%@ · %@ · %@",
	    IRACModeTitle(st.mode), fanText, st.swing ? @"扫风开" : @"扫风关"];

	UIButtonConfiguration *pwr = _acPowerButton.configuration;
	pwr.baseBackgroundColor = st.power ? UIColor.systemRedColor : UIColor.systemGreenColor;
	pwr.baseForegroundColor = UIColor.whiteColor;
	pwr.title = st.power ? @"关机" : @"开机";
	_acPowerButton.configuration = pwr;

	_acTempDownButton.enabled = !coolixFanOnly && st.temp_c > lo;
	_acTempUpButton.enabled = !coolixFanOnly && st.temp_c < hi;
	_acModeControl.selectedSegmentIndex = (NSInteger)st.mode;
	_acFanControl.selectedSegmentIndex = coolixFixedFan ? 0 : (NSInteger)st.fan;
	_acFanControl.enabled = !coolixFixedFan;

	UIButtonConfiguration *sw = _acSwingButton.configuration;
	sw.baseBackgroundColor = st.swing ? UIColor.systemBlueColor : UIColor.secondarySystemFillColor;
	sw.baseForegroundColor = st.swing ? UIColor.whiteColor : UIColor.labelColor;
	sw.title = st.swing ? @"扫风：已开启" : @"扫风：已关闭";
	_acSwingButton.configuration = sw;
}

- (void)sendACWithSwingToggle:(BOOL)swingToggle label:(NSString *)label
{
	enum ir_ac_proto proto = [self currentACProto];
	struct ir_ac_state st = _device.acState;

	[[IRDeviceStore sharedStore] save];
	[self refreshACUI];
	[_impact impactOccurred];
	[_impact prepare];

	dispatch_async(_queue, ^{
		struct annibale_ir_frame frame;

		ir_ac_frame(&frame, proto, &st, swingToggle);
		[self transmitFrame:&frame label:label];
	});
}

- (void)acTogglePower
{
	struct ir_ac_state st = _device.acState;

	st.power = !st.power;
	_device.acState = st;
	[self sendACWithSwingToggle:NO label:st.power ? @"开机" : @"关机"];
}

- (void)acTempDown
{
	enum ir_ac_proto proto = [self currentACProto];
	struct ir_ac_state st = _device.acState;

	if (st.temp_c > ir_ac_min_temp(proto)) {
		st.temp_c--;
	}
	st.power = YES;
	_device.acState = st;
	[self sendACWithSwingToggle:NO label:[NSString stringWithFormat:@"%u°C", st.temp_c]];
}

- (void)acTempUp
{
	enum ir_ac_proto proto = [self currentACProto];
	struct ir_ac_state st = _device.acState;

	if (st.temp_c < ir_ac_max_temp(proto)) {
		st.temp_c++;
	}
	st.power = YES;
	_device.acState = st;
	[self sendACWithSwingToggle:NO label:[NSString stringWithFormat:@"%u°C", st.temp_c]];
}

- (void)acModeChanged
{
	struct ir_ac_state st = _device.acState;

	st.mode = (enum ir_ac_mode)_acModeControl.selectedSegmentIndex;
	st.power = YES;
	_device.acState = st;
	[self sendACWithSwingToggle:NO label:IRACModeTitle(st.mode)];
}

- (void)acFanChanged
{
	struct ir_ac_state st = _device.acState;

	st.fan = (enum ir_ac_fan)_acFanControl.selectedSegmentIndex;
	st.power = YES;
	_device.acState = st;
	[self sendACWithSwingToggle:NO label:IRACFanTitle(st.fan)];
}

- (void)acToggleSwing
{
	struct ir_ac_state st = _device.acState;

	st.swing = !st.swing;
	if (!st.power && [self currentACProto] != IR_AC_COOLIX) {
		st.power = YES;
	}
	_device.acState = st;
	[self sendACWithSwingToggle:YES label:st.swing ? @"扫风开" : @"扫风关"];
}

#pragma mark - Preset Switching & Button Events

- (void)presetChanged
{
	_device.presetIndex = (NSUInteger)MAX(0, _presetControl.selectedSegmentIndex);
	[[IRDeviceStore sharedStore] save];
	if (_brand->is_ac) {
		[self refreshACUI];
	} else {
		[self refreshButtonEnabledState];
	}
}

- (void)refreshButtonEnabledState
{
	const struct ir_preset *preset = ir_preset_for(_brand, (unsigned)_device.presetIndex);

	for (UIButton *button in _keys) {
		button.enabled = ir_preset_has_key(preset, (enum ir_key)button.tag);
	}
}

- (void)keyDown:(UIButton *)button
{
	enum ir_key key = (enum ir_key)button.tag;
	NSString *label = button.accessibilityLabel ?: kKeyTitles[key];
	unsigned presetIdx = (unsigned)_device.presetIndex;
	unsigned press = atomic_fetch_add(&_press, 1) + 1;
	BOOL toggle = _rc5Toggle;

	_rc5Toggle = !_rc5Toggle;
	dispatch_async(_queue, ^{
		[self sendKey:key label:label presetIndex:presetIdx press:press toggle:toggle];
	});
	[_impact impactOccurred];
	[_impact prepare];
	[button.layer removeAllAnimations];
	[self colorButton:button pressed:YES];
	button.transform = CGAffineTransformMakeScale(0.88, 0.88);
}

- (void)keyUp:(UIButton *)button
{
	atomic_fetch_add(&_press, 1);
	[UIView transitionWithView:button duration:0.3
	    options:UIViewAnimationOptionTransitionCrossDissolve | UIViewAnimationOptionAllowUserInteraction
	    animations:^{
		[self colorButton:button pressed:NO];
	} completion:nil];
	[UIView animateWithDuration:0.4 delay:0 usingSpringWithDamping:0.45 initialSpringVelocity:0
	    options:UIViewAnimationOptionAllowUserInteraction | UIViewAnimationOptionBeginFromCurrentState
	    animations:^{
		button.transform = CGAffineTransformIdentity;
	} completion:nil];
}

#pragma mark - Hardware Transmission

- (BOOL)transmitFrame:(const struct annibale_ir_frame *)frame label:(NSString *)label
{
	NSString *result;
	BOOL ok = NO;

	if (_file < 0) {
		_file = open(ANNIBALE_IR_DEVICE, O_RDWR | O_CLOEXEC);
	}
	if (_file < 0) {
		result = @"此系统没有红外发射设备";
	} else if (ioctl(_file, ANNIBALE_IR_SEND, frame) != 0) {
		struct annibale_ir_status status = { 0 };
		int error = errno;

		(void)ioctl(_file, ANNIBALE_IR_STATUS, &status);
		result = [NSString stringWithFormat:@"%@ 发送失败：%s（%u）", label, strerror(error), status.step];
	} else {
		result = [label stringByAppendingString:@" 已发送"];
		ok = YES;
	}
	dispatch_async(dispatch_get_main_queue(), ^{
		self->_result.text = result;
	});
	return ok;
}

- (void)sendKey:(enum ir_key)key label:(NSString *)label presetIndex:(unsigned)presetIndex press:(unsigned)press toggle:(BOOL)toggle
{
	const struct ir_preset *preset = ir_preset_for(_brand, presetIndex);
	struct annibale_ir_frame frame;
	BOOL held = NO;

	if (preset == NULL) {
		return;
	}
	do {
		if (!ir_preset_frame(&frame, preset, key, held, toggle)) {
			break;
		}
		if (![self transmitFrame:&frame label:label]) {
			break;
		}
		held = YES;
	} while (ir_key_repeats(key) && atomic_load(&_press) == press);
}

@end
