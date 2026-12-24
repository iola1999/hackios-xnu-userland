/*
 * The remote control: a Xiaomi television and a China Mobile set-top box through the phone's infrared LED
 * (/dev/annibale-ir). The codes are ir_codes.h's.
 */
#import <UIKit/UIKit.h>

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <sys/ioctl.h>

#include "ir_codes.h"

static NSString *const kDevice = @"device";
static NSString *const kBox = @"box";

static NSString *const key_titles[IR_KEYS] = {
	@"电源", @"上", @"下", @"左", @"右", @"确定", @"返回", @"主页", @"菜单", @"音量加", @"音量减",
	@"静音", @"信号源", @"设置", @"频道加", @"频道减", @"0", @"1", @"2", @"3", @"4", @"5", @"6", @"7", @"8", @"9",
};

/* The keys that are shown as symbols; the others show their title. */
static NSString *const key_symbols[IR_KEYS] = {
	[IR_POWER] = @"power", [IR_UP] = @"chevron.up", [IR_DOWN] = @"chevron.down", [IR_LEFT] = @"chevron.left",
	[IR_RIGHT] = @"chevron.right", [IR_BACK] = @"arrow.uturn.backward", [IR_HOME] = @"house",
	[IR_MENU] = @"line.3.horizontal", [IR_VOLUME_UP] = @"speaker.plus", [IR_VOLUME_DOWN] = @"speaker.minus",
	[IR_MUTE] = @"speaker.slash", [IR_SOURCE] = @"rectangle.on.rectangle", [IR_SETTINGS] = @"gearshape",
	[IR_CHANNEL_UP] = @"plus", [IR_CHANNEL_DOWN] = @"minus",
};

@interface IRViewController : UIViewController
@end

@implementation IRViewController {
	UISegmentedControl *_deviceControl, *_boxControl;
	UILabel *_result;
	NSMutableArray<UIButton *> *_keys;
	UIImpactFeedbackGenerator *_impact;
	dispatch_queue_t _queue;
	int _file;                      /* the queue's */
	atomic_uint _press;             /* changes whenever a key goes down or up */
}

- (UIButton *)key:(enum ir_key)key
{
	UIButtonConfiguration *look = key == IR_POWER ? [UIButtonConfiguration filledButtonConfiguration] :
	    [UIButtonConfiguration grayButtonConfiguration];
	UIButton *button;

	if (key_symbols[key] != nil) {
		look.image = [UIImage systemImageNamed:key_symbols[key]];
	} else {
		look.title = key_titles[key];
	}
	look.cornerStyle = UIButtonConfigurationCornerStyleLarge;
	button = [UIButton buttonWithConfiguration:look primaryAction:nil];
	button.tag = key;
	[self color:button pressed:NO];
	button.accessibilityLabel = key_titles[key];
	[button addTarget:self action:@selector(down:) forControlEvents:UIControlEventTouchDown];
	/* a finger that slides off the key has let go of it */
	[button addTarget:self action:@selector(up:) forControlEvents:UIControlEventTouchUpInside | UIControlEventTouchDragExit |
	    UIControlEventTouchCancel];
	[_keys addObject:button];
	return button;
}

- (void)color:(UIButton *)button pressed:(BOOL)pressed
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

- (UIStackView *)stack:(NSArray<UIView *> *)views axis:(UILayoutConstraintAxis)axis
{
	UIStackView *stack = [[UIStackView alloc] initWithArrangedSubviews:views];

	stack.axis = axis;
	stack.spacing = 8;
	stack.distribution = UIStackViewDistributionFillEqually;
	return stack;
}

- (UIStackView *)row:(NSArray<UIView *> *)views
{
	return [self stack:views axis:UILayoutConstraintAxisHorizontal];
}

- (void)viewDidLoad
{
	NSUserDefaults *saved = NSUserDefaults.standardUserDefaults;
	NSMutableArray *boxes = [NSMutableArray array];
	UIStackView *volume, *arrows, *channel, *middle, *digits, *all;
	UILayoutGuide *safe = self.view.safeAreaLayoutGuide;

	[super viewDidLoad];
	self.view.backgroundColor = UIColor.systemBackgroundColor;
	_keys = [NSMutableArray array];
	_queue = dispatch_queue_create("com.annibale.irremote.send", DISPATCH_QUEUE_SERIAL);
	_file = -1;
	_impact = [UIImpactFeedbackGenerator feedbackGeneratorWithStyle:UIImpactFeedbackStyleMedium forView:self.view];

	_deviceControl = [[UISegmentedControl alloc] initWithItems:@[@"小米电视", @"机顶盒"]];
	_deviceControl.selectedSegmentIndex = [saved integerForKey:kDevice] == 1;
	for (unsigned i = 1; i <= IR_BOXES; i++) {
		[boxes addObject:[NSString stringWithFormat:@"%u", i]];
	}
	_boxControl = [[UISegmentedControl alloc] initWithItems:boxes];
	_boxControl.selectedSegmentIndex = MIN(MAX([saved integerForKey:kBox], 0), (NSInteger)IR_BOXES - 1);
	_boxControl.accessibilityLabel = @"编码方案";
	for (UISegmentedControl *control in @[_deviceControl, _boxControl]) {
		[control addTarget:self action:@selector(choose) forControlEvents:UIControlEventValueChanged];
	}

	volume = [self stack:@[[self key:IR_VOLUME_UP], [self key:IR_VOLUME_DOWN]] axis:UILayoutConstraintAxisVertical];
	channel = [self stack:@[[self key:IR_CHANNEL_UP], [self key:IR_CHANNEL_DOWN]] axis:UILayoutConstraintAxisVertical];
	arrows = [self stack:@[
		[self row:@[[UIView new], [self key:IR_UP], [UIView new]]],
		[self row:@[[self key:IR_LEFT], [self key:IR_OK], [self key:IR_RIGHT]]],
		[self row:@[[UIView new], [self key:IR_DOWN], [UIView new]]],
	] axis:UILayoutConstraintAxisVertical];
	middle = [self row:@[volume, arrows, channel]];
	middle.distribution = UIStackViewDistributionFill;
	middle.spacing = 16;
	digits = [self stack:@[
		[self row:@[[self key:IR_1], [self key:IR_2], [self key:IR_3]]],
		[self row:@[[self key:IR_4], [self key:IR_5], [self key:IR_6]]],
		[self row:@[[self key:IR_7], [self key:IR_8], [self key:IR_9]]],
		[self row:@[[UIView new], [self key:IR_0], [UIView new]]],
	] axis:UILayoutConstraintAxisVertical];

	_result = [[UILabel alloc] init];
	_result.font = [UIFont preferredFontForTextStyle:UIFontTextStyleFootnote];
	_result.textColor = UIColor.secondaryLabelColor;
	_result.textAlignment = NSTextAlignmentCenter;
	_result.numberOfLines = 2;
	_result.text = @" ";

	UIStackView *top = [self row:@[[self key:IR_POWER], [self key:IR_SOURCE], [self key:IR_MUTE]]];
	UIStackView *bottom = [self row:@[[self key:IR_BACK], [self key:IR_HOME], [self key:IR_MENU], [self key:IR_SETTINGS]]];
	all = [[UIStackView alloc] initWithArrangedSubviews:@[_deviceControl, _boxControl, top, middle, bottom, digits, _result]];
	all.axis = UILayoutConstraintAxisVertical;
	all.spacing = 16;
	all.translatesAutoresizingMaskIntoConstraints = NO;
	[self.view addSubview:all];
	[NSLayoutConstraint activateConstraints:@[
		[all.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor constant:20],
		[all.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor constant:-20],
		[all.topAnchor constraintEqualToAnchor:safe.topAnchor constant:12],
		[top.heightAnchor constraintEqualToConstant:52],
		[middle.heightAnchor constraintEqualToConstant:192],
		[bottom.heightAnchor constraintEqualToConstant:52],
		[digits.heightAnchor constraintEqualToConstant:208],
		[volume.widthAnchor constraintEqualToConstant:60],
		[channel.widthAnchor constraintEqualToConstant:60],
	]];
	[self choose];
}

- (void)viewDidAppear:(BOOL)animated
{
	[super viewDidAppear:animated];
	[_impact prepare];
}

- (void)choose
{
	BOOL box = _deviceControl.selectedSegmentIndex == 1;
	const uint16_t *codes = box ? ir_boxes[_boxControl.selectedSegmentIndex].codes : ir_tv_codes;

	[NSUserDefaults.standardUserDefaults setInteger:_deviceControl.selectedSegmentIndex forKey:kDevice];
	[NSUserDefaults.standardUserDefaults setInteger:_boxControl.selectedSegmentIndex forKey:kBox];
	_boxControl.hidden = !box;
	for (UIButton *key in _keys) {
		key.enabled = codes[key.tag] != 0;
	}
}

- (void)down:(UIButton *)button
{
	enum ir_key key = (enum ir_key)button.tag;
	int box = _deviceControl.selectedSegmentIndex == 1 ? (int)_boxControl.selectedSegmentIndex : -1;
	unsigned press = atomic_fetch_add(&_press, 1) + 1;

	dispatch_async(_queue, ^{
		[self send:key box:box press:press];
	});
	[_impact impactOccurred];
	[_impact prepare];
	/* at once: a short tap is over in 50 ms */
	[button.layer removeAllAnimations];
	[self color:button pressed:YES];
	button.transform = CGAffineTransformMakeScale(0.88, 0.88);
}

- (void)up:(UIButton *)button
{
	atomic_fetch_add(&_press, 1);
	[UIView transitionWithView:button duration:0.3 options:UIViewAnimationOptionTransitionCrossDissolve |
	    UIViewAnimationOptionAllowUserInteraction animations:^{
		[self color:button pressed:NO];
	} completion:nil];
	[UIView animateWithDuration:0.4 delay:0 usingSpringWithDamping:0.45 initialSpringVelocity:0
	    options:UIViewAnimationOptionAllowUserInteraction | UIViewAnimationOptionBeginFromCurrentState animations:^{
		button.transform = CGAffineTransformIdentity;
	} completion:nil];
}

/* On the queue: the key once, and on for as long as it is held. */
- (void)send:(enum ir_key)key box:(int)box press:(unsigned)press
{
	struct annibale_ir_frame frame;
	NSString *result;
	BOOL held = NO;

	if (_file < 0) {
		_file = open(ANNIBALE_IR_DEVICE, O_RDWR | O_CLOEXEC);
	}
	do {
		if (box < 0) {
			ir_tv_frame(&frame, key);
		} else {
			ir_box_frame(&frame, (unsigned)box, key, held);
		}
		if (_file < 0) {
			result = @"此系统没有红外发射设备";
			break;
		}
		if (ioctl(_file, ANNIBALE_IR_SEND, &frame) != 0) {
			struct annibale_ir_status status = { 0 };
			int error = errno;

			(void)ioctl(_file, ANNIBALE_IR_STATUS, &status);
			result = [NSString stringWithFormat:@"%@ 发送失败：%s（%u）", key_titles[key], strerror(error), status.step];
			break;
		}
		result = [key_titles[key] stringByAppendingString:@" 已发送"];
		held = YES;
	} while (ir_key_repeats(key) && atomic_load(&_press) == press);
	dispatch_async(dispatch_get_main_queue(), ^{
		self->_result.text = result;
	});
}

@end

@interface IRSceneDelegate : UIResponder <UIWindowSceneDelegate>
@property (nonatomic, strong) UIWindow *window;
@end

@implementation IRSceneDelegate

- (void)scene:(UIScene *)scene willConnectToSession:(__unused UISceneSession *)session
    options:(__unused UISceneConnectionOptions *)options
{
	self.window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene *)scene];
	self.window.rootViewController = [[IRViewController alloc] init];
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
