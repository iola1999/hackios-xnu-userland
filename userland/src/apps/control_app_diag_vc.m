/*
 * control_app_diag_vc.m - One-tap sanitized diagnostic report export, in-app
 * privacy-checked preview, clipboard copy, and UIActivityViewController share
 * sheet for AnnibaleControl.app (UX-15).
 */
#import "control_app_client.h"

@implementation AnnibaleDiagExportResult
@end

@implementation AnnibaleDiagViewController {
	UILabel *_summaryTitleLabel;
	UILabel *_summaryDetailLabel;
	UITextView *_previewView;
	UIActivityIndicatorView *_spinner;
	UIBarButtonItem *_shareItem;
	UIBarButtonItem *_copyItem;
	UIBarButtonItem *_refreshItem;
	AnnibaleDiagExportResult *_lastResult;
}

- (void)viewDidLoad
{
	[super viewDidLoad];
	self.title = @"脱敏诊断报告";
	self.navigationItem.largeTitleDisplayMode = UINavigationItemLargeTitleDisplayModeNever;
	self.view.backgroundColor = UIColor.systemGroupedBackgroundColor;

	_shareItem = [[UIBarButtonItem alloc]
	    initWithBarButtonSystemItem:UIBarButtonSystemItemAction
	                         target:self
	                         action:@selector(shareReport:)];
	_copyItem = [[UIBarButtonItem alloc]
	    initWithImage:[UIImage systemImageNamed:@"doc.on.doc"]
	            style:UIBarButtonItemStylePlain
	           target:self
	           action:@selector(copyReport)];
	_refreshItem = [[UIBarButtonItem alloc]
	    initWithBarButtonSystemItem:UIBarButtonSystemItemRefresh
	                         target:self
	                         action:@selector(runExport)];
	_shareItem.enabled = NO;
	_copyItem.enabled = NO;
	self.navigationItem.rightBarButtonItems = @[_shareItem, _copyItem, _refreshItem];

	[self setupLayout];
	[self runExport];
}

- (void)setupLayout
{
	UIView *card = [[UIView alloc] init];
	card.translatesAutoresizingMaskIntoConstraints = NO;
	card.backgroundColor = UIColor.secondarySystemGroupedBackgroundColor;
	card.layer.cornerRadius = 12.0;

	_summaryTitleLabel = [[UILabel alloc] init];
	_summaryTitleLabel.translatesAutoresizingMaskIntoConstraints = NO;
	_summaryTitleLabel.font = [UIFont preferredFontForTextStyle:UIFontTextStyleHeadline];
	_summaryTitleLabel.text = @"正在生成脱敏诊断报告…";

	_summaryDetailLabel = [[UILabel alloc] init];
	_summaryDetailLabel.translatesAutoresizingMaskIntoConstraints = NO;
	_summaryDetailLabel.font = [UIFont preferredFontForTextStyle:UIFontTextStyleFootnote];
	_summaryDetailLabel.textColor = UIColor.secondaryLabelColor;
	_summaryDetailLabel.numberOfLines = 0;
	_summaryDetailLabel.text = @"将自动隐藏序列号、IMEI、MAC、IP 地址、Wi-Fi 名称、凭据与个人路径。";

	_spinner = [[UIActivityIndicatorView alloc] initWithActivityIndicatorStyle:UIActivityIndicatorViewStyleMedium];
	_spinner.translatesAutoresizingMaskIntoConstraints = NO;
	_spinner.hidesWhenStopped = YES;

	[card addSubview:_summaryTitleLabel];
	[card addSubview:_summaryDetailLabel];
	[card addSubview:_spinner];

	_previewView = [[UITextView alloc] init];
	_previewView.translatesAutoresizingMaskIntoConstraints = NO;
	_previewView.editable = NO;
	_previewView.selectable = YES;
	_previewView.alwaysBounceVertical = YES;
	_previewView.backgroundColor = UIColor.secondarySystemGroupedBackgroundColor;
	_previewView.layer.cornerRadius = 12.0;
	_previewView.font = [UIFont monospacedSystemFontOfSize:11.0 weight:UIFontWeightRegular];
	_previewView.textColor = UIColor.labelColor;
	_previewView.textContainerInset = UIEdgeInsetsMake(12, 10, 12, 10);

	[self.view addSubview:card];
	[self.view addSubview:_previewView];

	UILayoutGuide *g = self.view.safeAreaLayoutGuide;
	[NSLayoutConstraint activateConstraints:@[
		[card.topAnchor constraintEqualToAnchor:g.topAnchor constant:12],
		[card.leadingAnchor constraintEqualToAnchor:g.leadingAnchor constant:16],
		[card.trailingAnchor constraintEqualToAnchor:g.trailingAnchor constant:-16],

		[_spinner.trailingAnchor constraintEqualToAnchor:card.trailingAnchor constant:-14],
		[_spinner.centerYAnchor constraintEqualToAnchor:_summaryTitleLabel.centerYAnchor],

		[_summaryTitleLabel.topAnchor constraintEqualToAnchor:card.topAnchor constant:12],
		[_summaryTitleLabel.leadingAnchor constraintEqualToAnchor:card.leadingAnchor constant:14],
		[_summaryTitleLabel.trailingAnchor constraintLessThanOrEqualToAnchor:_spinner.leadingAnchor constant:-8],

		[_summaryDetailLabel.topAnchor constraintEqualToAnchor:_summaryTitleLabel.bottomAnchor constant:4],
		[_summaryDetailLabel.leadingAnchor constraintEqualToAnchor:card.leadingAnchor constant:14],
		[_summaryDetailLabel.trailingAnchor constraintEqualToAnchor:card.trailingAnchor constant:-14],
		[_summaryDetailLabel.bottomAnchor constraintEqualToAnchor:card.bottomAnchor constant:-12],

		[_previewView.topAnchor constraintEqualToAnchor:card.bottomAnchor constant:12],
		[_previewView.leadingAnchor constraintEqualToAnchor:g.leadingAnchor constant:16],
		[_previewView.trailingAnchor constraintEqualToAnchor:g.trailingAnchor constant:-16],
		[_previewView.bottomAnchor constraintEqualToAnchor:g.bottomAnchor constant:-12],
	]];
}

- (void)runExport
{
	_shareItem.enabled = NO;
	_copyItem.enabled = NO;
	_refreshItem.enabled = NO;
	_summaryTitleLabel.text = @"正在收集并脱敏…";
	[_spinner startAnimating];

	[[AnnibaleSettingsClient sharedClient] exportDiagnosticWithCompletion:^(AnnibaleDiagExportResult *res) {
		[self->_spinner stopAnimating];
		self->_refreshItem.enabled = YES;
		self->_lastResult = res;

		if (!res.ok) {
			self->_summaryTitleLabel.text = @"生成失败";
			self->_summaryDetailLabel.text = res.errorMessage ?: @"未连接到控制服务";
			self->_previewView.text = @"";
			return;
		}

		double kb = (double)res.bytes / 1024.0;
		self->_summaryTitleLabel.text = [NSString stringWithFormat:@"已就绪 · %.1f KB", kb];
		self->_summaryDetailLabel.text = [NSString stringWithFormat:
		    @"已自动隐藏 %u 处隐私字段（MAC %u / IP %u / 密钥与标识 %u / 路径 %u / 通信标识 %u）。分享前可在下方核对全文。",
		    res.redactedTotal, res.redactedMac, res.redactedIp,
		    res.redactedSecret, res.redactedPath, res.redactedTelecom];
		self->_previewView.text = res.content ?: @"";
		self->_shareItem.enabled = (res.path.length > 0 || res.content.length > 0);
		self->_copyItem.enabled = (res.content.length > 0);
	}];
}

- (void)shareReport:(UIBarButtonItem *)sender
{
	if (_lastResult == nil || !_lastResult.ok) {
		return;
	}
	NSMutableArray *items = [NSMutableArray array];
	if (_lastResult.path.length > 0 &&
	    [[NSFileManager defaultManager] isReadableFileAtPath:_lastResult.path]) {
		[items addObject:[NSURL fileURLWithPath:_lastResult.path]];
	} else if (_lastResult.content.length > 0) {
		[items addObject:_lastResult.content];
	}
	if (items.count == 0) {
		return;
	}
	UIActivityViewController *vc = [[UIActivityViewController alloc] initWithActivityItems:items
	                                                               applicationActivities:nil];
	vc.popoverPresentationController.barButtonItem = sender;
	[self presentViewController:vc animated:YES completion:nil];
}

- (void)copyReport
{
	if (_lastResult == nil || _lastResult.content.length == 0) {
		return;
	}
	UIPasteboard.generalPasteboard.string = _lastResult.content;
	UIAlertController *ac = [UIAlertController alertControllerWithTitle:@"已复制到剪贴板"
	    message:[NSString stringWithFormat:@"共 %.1f KB 脱敏报告，可直接粘贴到问题反馈。",
	        (double)_lastResult.bytes / 1024.0]
	    preferredStyle:UIAlertControllerStyleAlert];
	[ac addAction:[UIAlertAction actionWithTitle:@"好" style:UIAlertActionStyleDefault handler:nil]];
	[self presentViewController:ac animated:YES completion:nil];
}

@end
