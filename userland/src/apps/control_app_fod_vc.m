/*
 * control_app_fod_vc.m - Touch ID under-display indicator style configurator
 * with an interactive Ready / Pressed live preview stage.
 */
#import "control_app_client.h"
#import "annibale_fod_render.h"

#import <QuartzCore/QuartzCore.h>

@interface AnnibaleFODPreviewView : UIView
@property (nonatomic, assign) struct ann_fod_config config;
@property (nonatomic, assign) BOOL pressed;
- (void)applyConfigAnimated:(BOOL)restartAnim;
@end

@implementation AnnibaleFODPreviewView {
	CAGradientLayer *_bgLayer;
	CALayer *_fodRoot;
	CAShapeLayer *_waveLayer;
	CAShapeLayer *_haloLayer;
	CAShapeLayer *_detailLayer;
	UILabel *_clockLabel;
	UILabel *_hintLabel;
	UIImpactFeedbackGenerator *_haptic;
}

- (instancetype)initWithFrame:(CGRect)frame
{
	self = [super initWithFrame:frame];
	if (self != nil) {
		self.clipsToBounds = YES;
		self.layer.cornerRadius = 24.0;
		self.layer.cornerCurve = kCACornerCurveContinuous;

		_bgLayer = [CAGradientLayer layer];
		_bgLayer.colors = @[
			(id)[UIColor colorWithRed:0.06 green:0.09 blue:0.16 alpha:1.0].CGColor,
			(id)[UIColor colorWithRed:0.09 green:0.14 blue:0.24 alpha:1.0].CGColor,
			(id)[UIColor colorWithRed:0.04 green:0.06 blue:0.11 alpha:1.0].CGColor,
		];
		_bgLayer.startPoint = CGPointMake(0.2, 0.0);
		_bgLayer.endPoint = CGPointMake(0.8, 1.0);
		[self.layer addSublayer:_bgLayer];

		_clockLabel = [[UILabel alloc] init];
		_clockLabel.text = @"9:41";
		_clockLabel.textColor = [UIColor colorWithWhite:1.0 alpha:0.24];
		_clockLabel.font = [UIFont systemFontOfSize:34 weight:UIFontWeightBold];
		_clockLabel.textAlignment = NSTextAlignmentCenter;
		_clockLabel.translatesAutoresizingMaskIntoConstraints = NO;
		[self addSubview:_clockLabel];

		_hintLabel = [[UILabel alloc] init];
		_hintLabel.textColor = [UIColor colorWithWhite:1.0 alpha:0.62];
		_hintLabel.font = [UIFont preferredFontForTextStyle:UIFontTextStyleFootnote];
		_hintLabel.textAlignment = NSTextAlignmentCenter;
		_hintLabel.translatesAutoresizingMaskIntoConstraints = NO;
		[self addSubview:_hintLabel];

		[NSLayoutConstraint activateConstraints:@[
			[_clockLabel.topAnchor constraintEqualToAnchor:self.topAnchor constant:14],
			[_clockLabel.centerXAnchor constraintEqualToAnchor:self.centerXAnchor],
			[_hintLabel.bottomAnchor constraintEqualToAnchor:self.bottomAnchor constant:-12],
			[_hintLabel.centerXAnchor constraintEqualToAnchor:self.centerXAnchor],
		]];

		CGRect box = CGRectMake(0.0, 0.0, ANN_FOD_BASE_BOX_PT, ANN_FOD_BASE_BOX_PT);
		CGPoint mid = CGPointMake(ANN_FOD_BASE_CENTER_PT, ANN_FOD_BASE_CENTER_PT);

		_fodRoot = [CALayer layer];
		_fodRoot.bounds = box;

		_waveLayer = [CAShapeLayer layer];
		_waveLayer.bounds = box;
		_waveLayer.position = mid;
		_waveLayer.fillColor = NULL;

		_haloLayer = [CAShapeLayer layer];
		_haloLayer.bounds = box;
		_haloLayer.position = mid;

		_detailLayer = [CAShapeLayer layer];
		_detailLayer.bounds = box;
		_detailLayer.position = mid;
		_detailLayer.lineCap = kCALineCapRound;
		_detailLayer.lineJoin = kCALineJoinRound;

		[_fodRoot addSublayer:_waveLayer];
		[_fodRoot addSublayer:_haloLayer];
		[_fodRoot addSublayer:_detailLayer];
		[self.layer addSublayer:_fodRoot];

		_haptic = [[UIImpactFeedbackGenerator alloc] initWithStyle:UIImpactFeedbackStyleLight];
		UILongPressGestureRecognizer *press = [[UILongPressGestureRecognizer alloc]
		    initWithTarget:self action:@selector(handlePress:)];
		press.minimumPressDuration = 0.04;
		[self addGestureRecognizer:press];
	}
	return self;
}

- (void)layoutSubviews
{
	[super layoutSubviews];
	[CATransaction begin];
	[CATransaction setDisableActions:YES];
	_bgLayer.frame = self.bounds;
	_fodRoot.position = CGPointMake(CGRectGetMidX(self.bounds), CGRectGetMidY(self.bounds) + 12.0);
	[CATransaction commit];
}

- (void)handlePress:(UILongPressGestureRecognizer *)gr
{
	if (gr.state == UIGestureRecognizerStateBegan) {
		self.pressed = YES;
		[_haptic impactOccurred];
		[self applyConfigAnimated:YES];
	} else if (gr.state == UIGestureRecognizerStateEnded ||
	           gr.state == UIGestureRecognizerStateCancelled ||
	           gr.state == UIGestureRecognizerStateFailed) {
		self.pressed = NO;
		[self applyConfigAnimated:YES];
	}
}

- (void)startPulseAnimationForStyle:(uint32_t)style pressed:(BOOL)pressed
{
	[_waveLayer removeAllAnimations];
	if (style == ANN_FOD_STYLE_HIDDEN) {
		return;
	}
	double dur = pressed ? 0.65 : (style == ANN_FOD_STYLE_MINIMAL_RING ? 2.2 : 1.85);
	double fromScale = (style == ANN_FOD_STYLE_SOFT_HALO) ? 0.86 : 0.96;
	double toScale = pressed ? 1.50 : (style == ANN_FOD_STYLE_MINIMAL_RING ? 1.12 : 1.18);
	double fromAlpha = pressed ? 0.88 : (style == ANN_FOD_STYLE_SOFT_HALO ? 0.45 : 0.55);

	CABasicAnimation *scale = [CABasicAnimation animationWithKeyPath:@"transform.scale"];
	scale.fromValue = @(fromScale);
	scale.toValue = @(toScale);
	scale.duration = dur;
	scale.repeatCount = HUGE_VALF;
	scale.removedOnCompletion = NO;

	CABasicAnimation *alpha = [CABasicAnimation animationWithKeyPath:@"opacity"];
	alpha.fromValue = @(fromAlpha);
	alpha.toValue = @(0.0);
	alpha.duration = dur;
	alpha.repeatCount = HUGE_VALF;
	alpha.removedOnCompletion = NO;

	[_waveLayer addAnimation:scale forKey:@"fodScale"];
	[_waveLayer addAnimation:alpha forKey:@"fodAlpha"];
}

- (void)applyConfigAnimated:(BOOL)restartAnim
{
	struct ann_fod_palette pal = ann_fod_palette_for(_config.color_preset);
	const struct ann_fod_rgba base = _pressed ? pal.highlight : pal.accent;
	CGFloat scale = (CGFloat)_config.scale_pct / 100.0;
	float opacity = (float)_config.opacity_pct / 100.0f;

	[CATransaction begin];
	[CATransaction setDisableActions:YES];

	_fodRoot.transform = CATransform3DMakeScale(scale, scale, 1.0);
	_fodRoot.opacity = opacity;

	if (_config.style == ANN_FOD_STYLE_HIDDEN) {
		_fodRoot.hidden = YES;
		[_waveLayer removeAllAnimations];
		_hintLabel.text = @"已隐藏界面图标 · 指纹识别保持启用";
		[CATransaction commit];
		return;
	}

	_fodRoot.hidden = NO;
	_hintLabel.text = _pressed ? @"正在按压识别" : @"按住预览按压效果";

	CGColorRef shadowCol = CGColorCreateSRGB(pal.shadow.r, pal.shadow.g, pal.shadow.b, 1.0);
	if (_config.style == ANN_FOD_STYLE_CLASSIC) {
		CGPathRef disc = ann_fod_create_disc_path(28.0);
		CGPathRef ridges = ann_fod_create_classic_ridges_path();
		CGColorRef haloFill = CGColorCreateSRGB(base.r, base.g, base.b, _pressed ? 0.28 : 0.14);
		CGColorRef haloStroke = CGColorCreateSRGB(base.r, base.g, base.b, _pressed ? 0.96 : 0.65);
		CGColorRef waveStroke = CGColorCreateSRGB(base.r, base.g, base.b, _pressed ? 0.90 : 0.65);
		CGColorRef ridgeStroke = CGColorCreateSRGB(base.r, base.g, base.b, _pressed ? 1.0 : 0.95);

		_waveLayer.path = disc;
		_waveLayer.strokeColor = waveStroke;
		_waveLayer.lineWidth = 1.6;
		_haloLayer.path = disc;
		_haloLayer.fillColor = haloFill;
		_haloLayer.strokeColor = haloStroke;
		_haloLayer.lineWidth = _pressed ? 1.9 : 1.3;
		_detailLayer.path = ridges;
		_detailLayer.fillColor = NULL;
		_detailLayer.strokeColor = ridgeStroke;
		_detailLayer.lineWidth = 1.85;
		_detailLayer.shadowColor = shadowCol;
		_detailLayer.shadowOpacity = 0.35f;
		_detailLayer.shadowRadius = 2.5;
		_detailLayer.shadowOffset = CGSizeZero;

		CGPathRelease(disc);
		CGPathRelease(ridges);
		CGColorRelease(haloFill);
		CGColorRelease(haloStroke);
		CGColorRelease(waveStroke);
		CGColorRelease(ridgeStroke);
	} else if (_config.style == ANN_FOD_STYLE_MINIMAL_RING) {
		CGPathRef outer = ann_fod_create_disc_path(28.0);
		CGPathRef inner = ann_fod_create_glass_inner_path();
		CGColorRef glassFill = CGColorCreateSRGB(1.0, 1.0, 1.0, _pressed ? 0.22 : 0.11);
		CGColorRef rimStroke = CGColorCreateSRGB(base.r, base.g, base.b, _pressed ? 0.98 : 0.85);
		CGColorRef waveStroke = CGColorCreateSRGB(1.0, 1.0, 1.0, _pressed ? 0.72 : 0.42);
		CGColorRef innerStroke = CGColorCreateSRGB(1.0, 1.0, 1.0, _pressed ? 0.85 : 0.55);

		_waveLayer.path = outer;
		_waveLayer.strokeColor = waveStroke;
		_waveLayer.lineWidth = 1.2;
		_haloLayer.path = outer;
		_haloLayer.fillColor = glassFill;
		_haloLayer.strokeColor = rimStroke;
		_haloLayer.lineWidth = _pressed ? 2.8 : 2.1;
		_detailLayer.path = inner;
		_detailLayer.fillColor = NULL;
		_detailLayer.strokeColor = innerStroke;
		_detailLayer.lineWidth = 1.0;
		_detailLayer.shadowColor = shadowCol;
		_detailLayer.shadowOpacity = 0.25f;
		_detailLayer.shadowRadius = 4.0;
		_detailLayer.shadowOffset = CGSizeZero;

		CGPathRelease(outer);
		CGPathRelease(inner);
		CGColorRelease(glassFill);
		CGColorRelease(rimStroke);
		CGColorRelease(waveStroke);
		CGColorRelease(innerStroke);
	} else {
		/* ANN_FOD_STYLE_SOFT_HALO */
		CGPathRef waveRing = ann_fod_create_disc_path(26.0);
		CGPathRef midGlow = ann_fod_create_disc_path(18.0);
		CGPathRef coreDot = ann_fod_create_halo_core_path();
		CGColorRef midFill = CGColorCreateSRGB(base.r, base.g, base.b, _pressed ? 0.34 : 0.20);
		CGColorRef midStroke = CGColorCreateSRGB(base.r, base.g, base.b, _pressed ? 0.60 : 0.32);
		CGColorRef waveStroke = CGColorCreateSRGB(base.r, base.g, base.b, _pressed ? 0.85 : 0.50);
		CGColorRef coreFill = CGColorCreateSRGB(base.r, base.g, base.b, _pressed ? 1.0 : 0.92);

		_waveLayer.path = waveRing;
		_waveLayer.strokeColor = waveStroke;
		_waveLayer.lineWidth = 2.0;
		_haloLayer.path = midGlow;
		_haloLayer.fillColor = midFill;
		_haloLayer.strokeColor = midStroke;
		_haloLayer.lineWidth = 1.0;
		_detailLayer.path = coreDot;
		_detailLayer.fillColor = coreFill;
		_detailLayer.strokeColor = NULL;
		_detailLayer.lineWidth = 0.0;
		_detailLayer.shadowColor = coreFill;
		_detailLayer.shadowOpacity = 0.75f;
		_detailLayer.shadowRadius = _pressed ? 10.0 : 6.0;
		_detailLayer.shadowOffset = CGSizeZero;

		CGPathRelease(waveRing);
		CGPathRelease(midGlow);
		CGPathRelease(coreDot);
		CGColorRelease(midFill);
		CGColorRelease(midStroke);
		CGColorRelease(waveStroke);
		CGColorRelease(coreFill);
	}
	CGColorRelease(shadowCol);

	if (restartAnim) {
		[self startPulseAnimationForStyle:_config.style pressed:_pressed];
	}
	[CATransaction commit];
}

@end

@implementation AnnibaleFODViewController {
	struct ann_fod_config _cfg;
	AnnibaleFODPreviewView *_preview;
	UISlider *_scaleSlider;
	UILabel *_scaleValueLabel;
	UISlider *_opacitySlider;
	UILabel *_opacityValueLabel;
	UIStackView *_swatchStack;
}

- (instancetype)init
{
	return [super initWithStyle:UITableViewStyleInsetGrouped];
}

- (void)viewDidLoad
{
	[super viewDidLoad];
	self.title = @"Touch ID 指示器";
	self.navigationItem.largeTitleDisplayMode = UINavigationItemLargeTitleDisplayModeNever;
	_cfg = [AnnibaleSettingsClient sharedClient].currentFOD;
	[self buildHeaderPreview];
}

- (void)viewWillAppear:(BOOL)animated
{
	[super viewWillAppear:animated];
	_cfg = [AnnibaleSettingsClient sharedClient].currentFOD;
	_preview.config = _cfg;
	[_preview applyConfigAnimated:YES];
	[self.tableView reloadData];
}

- (void)buildHeaderPreview
{
	UIView *container = [[UIView alloc] initWithFrame:CGRectMake(0, 0, self.view.bounds.size.width, 214)];
	_preview = [[AnnibaleFODPreviewView alloc] initWithFrame:CGRectZero];
	_preview.translatesAutoresizingMaskIntoConstraints = NO;
	_preview.config = _cfg;
	[container addSubview:_preview];

	[NSLayoutConstraint activateConstraints:@[
		[_preview.topAnchor constraintEqualToAnchor:container.topAnchor constant:12],
		[_preview.bottomAnchor constraintEqualToAnchor:container.bottomAnchor constant:-6],
		[_preview.leadingAnchor constraintEqualToAnchor:container.leadingAnchor constant:20],
		[_preview.trailingAnchor constraintEqualToAnchor:container.trailingAnchor constant:-20],
	]];
	self.tableView.tableHeaderView = container;
	[_preview applyConfigAnimated:YES];
}

- (void)commitConfig
{
	struct ann_fod_config snap = _cfg;
	[[AnnibaleSettingsClient sharedClient] setFOD:snap completion:^(BOOL ok, BOOL applied, BOOL reboot, NSString *msg) {
		(void)applied;
		(void)reboot;
		if (!ok && msg.length > 0) {
			UIAlertController *ac = [UIAlertController alertControllerWithTitle:@"无法保存样式"
			    message:msg preferredStyle:UIAlertControllerStyleAlert];
			[ac addAction:[UIAlertAction actionWithTitle:@"好" style:UIAlertActionStyleDefault handler:nil]];
			[self presentViewController:ac animated:YES completion:nil];
		}
	}];
}

- (void)scaleSliderChanged:(UISlider *)slider
{
	uint32_t rounded = (uint32_t)(((int)lroundf(slider.value) + 2) / 5 * 5);
	if (rounded < ANN_FOD_SCALE_MIN) rounded = ANN_FOD_SCALE_MIN;
	if (rounded > ANN_FOD_SCALE_MAX) rounded = ANN_FOD_SCALE_MAX;
	_cfg.scale_pct = rounded;
	_scaleValueLabel.text = [NSString stringWithFormat:@"%u%%", rounded];
	_preview.config = _cfg;
	[_preview applyConfigAnimated:NO];
}

- (void)opacitySliderChanged:(UISlider *)slider
{
	uint32_t rounded = (uint32_t)(((int)lroundf(slider.value) + 2) / 5 * 5);
	if (rounded < ANN_FOD_OPACITY_MIN) rounded = ANN_FOD_OPACITY_MIN;
	if (rounded > ANN_FOD_OPACITY_MAX) rounded = ANN_FOD_OPACITY_MAX;
	_cfg.opacity_pct = rounded;
	_opacityValueLabel.text = [NSString stringWithFormat:@"%u%%", rounded];
	_preview.config = _cfg;
	[_preview applyConfigAnimated:NO];
}

- (void)sliderTouchEnded:(__unused UISlider *)slider
{
	[self commitConfig];
}

- (void)swatchTapped:(UIButton *)btn
{
	uint32_t preset = (uint32_t)btn.tag;
	if (preset >= ANN_FOD_COLOR_COUNT) {
		return;
	}
	_cfg.color_preset = preset;
	_preview.config = _cfg;
	[_preview applyConfigAnimated:YES];
	[self refreshSwatchSelection];
	[self commitConfig];
}

- (void)refreshSwatchSelection
{
	for (UIView *v in _swatchStack.arrangedSubviews) {
		BOOL selected = ((uint32_t)v.tag == _cfg.color_preset);
		v.layer.borderWidth = selected ? 3.0 : 1.0;
		v.layer.borderColor = selected ? UIColor.labelColor.CGColor : UIColor.separatorColor.CGColor;
	}
}

#pragma mark - UITableViewDataSource

- (NSInteger)numberOfSectionsInTableView:(__unused UITableView *)tableView
{
	return 4;
}

- (NSString *)tableView:(__unused UITableView *)tableView titleForHeaderInSection:(NSInteger)section
{
	switch (section) {
	case 0: return @"视觉样式";
	case 1: return @"尺寸与不透明度";
	case 2: return @"强调色";
	default: return nil;
	}
}

- (NSString *)tableView:(__unused UITableView *)tableView titleForFooterInSection:(NSInteger)section
{
	if (section == 0) {
		return @"切换后立即同步至锁屏和生物识别弹窗，并在重启后保留。";
	}
	return nil;
}

- (NSInteger)tableView:(__unused UITableView *)tableView numberOfRowsInSection:(NSInteger)section
{
	switch (section) {
	case 0: return ANN_FOD_STYLE_COUNT;
	case 1: return 2;
	case 2: return 1;
	case 3: return 1;
	default: return 0;
	}
}

- (UITableViewCell *)makeSliderCellTitle:(NSString *)title
                               valueText:(NSString *)valText
                                     min:(float)minVal
                                     max:(float)maxVal
                                   value:(float)curVal
                                  action:(SEL)action
                              outSlider:(UISlider * __strong *)outSlider
                               outLabel:(UILabel * __strong *)outLabel
{
	UITableViewCell *cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleDefault reuseIdentifier:nil];
	cell.selectionStyle = UITableViewCellSelectionStyleNone;

	UILabel *t = [[UILabel alloc] init];
	t.text = title;
	t.font = [UIFont preferredFontForTextStyle:UIFontTextStyleBody];

	UILabel *v = [[UILabel alloc] init];
	v.text = valText;
	v.textColor = UIColor.secondaryLabelColor;
	v.font = [UIFont monospacedDigitSystemFontOfSize:15 weight:UIFontWeightMedium];

	UIStackView *top = [[UIStackView alloc] initWithArrangedSubviews:@[t, v]];
	top.axis = UILayoutConstraintAxisHorizontal;
	top.distribution = UIStackViewDistributionEqualSpacing;

	UISlider *s = [[UISlider alloc] init];
	s.minimumValue = minVal;
	s.maximumValue = maxVal;
	s.value = curVal;
	[s addTarget:self action:action forControlEvents:UIControlEventValueChanged];
	[s addTarget:self action:@selector(sliderTouchEnded:)
	    forControlEvents:UIControlEventTouchUpInside | UIControlEventTouchUpOutside | UIControlEventTouchCancel];

	UIStackView *stack = [[UIStackView alloc] initWithArrangedSubviews:@[top, s]];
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

	*outSlider = s;
	*outLabel = v;
	return cell;
}

- (UITableViewCell *)tableView:(UITableView *)tableView cellForRowAtIndexPath:(NSIndexPath *)indexPath
{
	if (indexPath.section == 0) {
		UITableViewCell *cell = [tableView dequeueReusableCellWithIdentifier:@"style"];
		if (cell == nil) {
			cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleSubtitle reuseIdentifier:@"style"];
		}
		uint32_t st = (uint32_t)indexPath.row;
		UIListContentConfiguration *cfg = [cell defaultContentConfiguration];
		cfg.text = [NSString stringWithUTF8String:ann_fod_style_title(st)];
		cfg.secondaryText = [NSString stringWithUTF8String:ann_fod_style_subtitle(st)];
		cfg.secondaryTextProperties.color = UIColor.secondaryLabelColor;
		static NSString *const symbols[ANN_FOD_STYLE_COUNT] = {
			@"touchid", @"circle.circle", @"smallcircle.filled.circle", @"eye.slash"
		};
		cfg.image = [UIImage systemImageNamed:symbols[st]];
		cfg.imageProperties.tintColor = UIColor.systemBlueColor;
		cell.contentConfiguration = cfg;
		cell.accessoryType = (_cfg.style == st) ? UITableViewCellAccessoryCheckmark : UITableViewCellAccessoryNone;
		return cell;
	}
	if (indexPath.section == 1) {
		if (indexPath.row == 0) {
			return [self makeSliderCellTitle:@"图标大小"
			                       valueText:[NSString stringWithFormat:@"%u%%", _cfg.scale_pct]
			                             min:(float)ANN_FOD_SCALE_MIN
			                             max:(float)ANN_FOD_SCALE_MAX
			                           value:(float)_cfg.scale_pct
			                          action:@selector(scaleSliderChanged:)
			                      outSlider:&_scaleSlider
			                       outLabel:&_scaleValueLabel];
		}
		return [self makeSliderCellTitle:@"图标不透明度"
		                       valueText:[NSString stringWithFormat:@"%u%%", _cfg.opacity_pct]
		                             min:(float)ANN_FOD_OPACITY_MIN
		                             max:(float)ANN_FOD_OPACITY_MAX
		                           value:(float)_cfg.opacity_pct
		                          action:@selector(opacitySliderChanged:)
		                      outSlider:&_opacitySlider
		                       outLabel:&_opacityValueLabel];
	}
	if (indexPath.section == 2) {
		UITableViewCell *cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleDefault reuseIdentifier:nil];
		cell.selectionStyle = UITableViewCellSelectionStyleNone;
		NSMutableArray<UIButton *> *buttons = [NSMutableArray arrayWithCapacity:ANN_FOD_COLOR_COUNT];
		for (uint32_t i = 0; i < ANN_FOD_COLOR_COUNT; i++) {
			struct ann_fod_palette pal = ann_fod_palette_for(i);
			UIButton *b = [UIButton buttonWithType:UIButtonTypeCustom];
			b.tag = (NSInteger)i;
			b.backgroundColor = [UIColor colorWithRed:pal.accent.r green:pal.accent.g blue:pal.accent.b alpha:1.0];
			b.layer.cornerRadius = 18.0;
			b.accessibilityLabel = [NSString stringWithUTF8String:ann_fod_color_title(i)];
			[b.widthAnchor constraintEqualToConstant:36.0].active = YES;
			[b.heightAnchor constraintEqualToConstant:36.0].active = YES;
			[b addTarget:self action:@selector(swatchTapped:) forControlEvents:UIControlEventTouchUpInside];
			[buttons addObject:b];
		}
		_swatchStack = [[UIStackView alloc] initWithArrangedSubviews:buttons];
		_swatchStack.axis = UILayoutConstraintAxisHorizontal;
		_swatchStack.distribution = UIStackViewDistributionEqualSpacing;
		_swatchStack.alignment = UIStackViewAlignmentCenter;
		_swatchStack.translatesAutoresizingMaskIntoConstraints = NO;
		[cell.contentView addSubview:_swatchStack];
		[NSLayoutConstraint activateConstraints:@[
			[_swatchStack.topAnchor constraintEqualToAnchor:cell.contentView.topAnchor constant:12],
			[_swatchStack.bottomAnchor constraintEqualToAnchor:cell.contentView.bottomAnchor constant:-12],
			[_swatchStack.leadingAnchor constraintEqualToAnchor:cell.contentView.leadingAnchor constant:24],
			[_swatchStack.trailingAnchor constraintEqualToAnchor:cell.contentView.trailingAnchor constant:-24],
		]];
		[self refreshSwatchSelection];
		return cell;
	}

	UITableViewCell *reset = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleDefault reuseIdentifier:nil];
	UIListContentConfiguration *rcfg = [reset defaultContentConfiguration];
	rcfg.text = @"恢复 Touch ID 默认样式";
	rcfg.textProperties.color = UIColor.systemRedColor;
	rcfg.textProperties.alignment = UIListContentTextAlignmentCenter;
	reset.contentConfiguration = rcfg;
	return reset;
}

- (void)tableView:(UITableView *)tableView didSelectRowAtIndexPath:(NSIndexPath *)indexPath
{
	[tableView deselectRowAtIndexPath:indexPath animated:YES];
	if (indexPath.section == 0) {
		_cfg.style = (uint32_t)indexPath.row;
		_preview.config = _cfg;
		[_preview applyConfigAnimated:YES];
		[tableView reloadSections:[NSIndexSet indexSetWithIndex:0] withRowAnimation:UITableViewRowAnimationNone];
		[self commitConfig];
	} else if (indexPath.section == 3) {
		[[AnnibaleSettingsClient sharedClient] resetGroup:ANN_GROUP_TOUCHID_UI completion:^(BOOL ok, BOOL applied, BOOL reboot, NSString *msg) {
			(void)applied;
			(void)reboot;
			if (ok) {
				self->_cfg = [AnnibaleSettingsClient sharedClient].currentFOD;
				self->_preview.config = self->_cfg;
				[self->_preview applyConfigAnimated:YES];
				[self.tableView reloadData];
			} else if (msg.length > 0) {
				UIAlertController *ac = [UIAlertController alertControllerWithTitle:@"重置失败"
				    message:msg preferredStyle:UIAlertControllerStyleAlert];
				[ac addAction:[UIAlertAction actionWithTitle:@"好" style:UIAlertActionStyleDefault handler:nil]];
				[self presentViewController:ac animated:YES completion:nil];
			}
		}];
	}
}

@end
