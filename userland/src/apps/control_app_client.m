/*
 * control_app_client.m - Thread-safe UNIX domain socket client for annibale-settingsd
 * plus direct read-only sysctlbyname() telemetry snapshots.
 */
#import "control_app_client.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

@implementation AnnibaleTelemetry

- (instancetype)init
{
	self = [super init];
	if (self != nil) {
		_socPct = -1;
		_voltageMv = -1;
		_tempC = -273;
		_chargerAction = -1;
		_chargerStateText = @"";
		_backlightCapText = @"";
		_activeBootargs = @"";
	}
	return self;
}

- (double)netPowerWatts
{
	if (self.voltageMv <= 0) {
		return 0.0;
	}
	return ((double)self.voltageMv * (double)self.currentMa) / 1000000.0;
}

- (NSInteger)batteryHealthPercent
{
	if (self.fullUah <= 0 || self.designUah <= 0) {
		return -1;
	}
	NSInteger pct = (NSInteger)(((int64_t)self.fullUah * 100 + self.designUah / 2) / self.designUah);
	if (pct < 1) pct = 1;
	if (pct > 105) pct = 105;
	return pct;
}

- (NSString *)powerBadgeText
{
	if (!self.batteryPresent) {
		return @"无电池读数";
	}
	if (self.batteryOnly) {
		return @"仅电池供电";
	}
	if (self.charging) {
		return @"充电中";
	}
	if (self.chargerPresent && self.socPct >= 99) {
		return @"已充满";
	}
	if (self.chargerPresent) {
		return @"已接电源";
	}
	return @"电池供电";
}

@end

static BOOL
read_sysctl_int(const char *name, int32_t *outVal)
{
	int v = 0;
	size_t len = sizeof(v);
	if (sysctlbyname(name, &v, &len, NULL, 0) != 0) {
		return NO;
	}
	if (outVal != NULL) {
		*outVal = (int32_t)v;
	}
	return YES;
}

static NSString *
read_sysctl_string(const char *name)
{
	char buf[4096];
	size_t len = sizeof(buf) - 1;
	memset(buf, 0, sizeof(buf));
	if (sysctlbyname(name, buf, &len, NULL, 0) != 0) {
		return @"";
	}
	buf[sizeof(buf) - 1] = '\0';
	return [NSString stringWithUTF8String:buf] ?: @"";
}

static int
parse_kv_int(const char *line, const char *prefix, int *outVal)
{
	const char *at = strstr(line, prefix);
	if (at == NULL) {
		return 0;
	}
	at += strlen(prefix);
	char *end = NULL;
	long v = strtol(at, &end, 10);
	if (end == at) {
		return 0;
	}
	*outVal = (int)v;
	return 1;
}

@implementation AnnibaleSettingsClient {
	dispatch_queue_t _ioQueue;
	struct ann_settings_state _state;
	BOOL _daemonConnected;
	BOOL _bootargsEditedInSession;
	NSString *_stagedBootargs;
	NSString *_lastError;
}

+ (instancetype)sharedClient
{
	static AnnibaleSettingsClient *shared;
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		shared = [[AnnibaleSettingsClient alloc] init];
	});
	return shared;
}

- (instancetype)init
{
	self = [super init];
	if (self != nil) {
		_ioQueue = dispatch_queue_create("com.annibale.control.ipc", DISPATCH_QUEUE_SERIAL);
		ann_settings_init_defaults(&_state);
		_stagedBootargs = @"";
		_daemonConnected = NO;
		/* Best-effort immediate local read before daemon handshake finishes. */
		(void)ann_settings_load_plist(ANN_SETTINGS_PLIST_DEFAULT, &_state);
	}
	return self;
}

- (BOOL)daemonConnected
{
	__block BOOL v;
	dispatch_sync(_ioQueue, ^{ v = self->_daemonConnected; });
	return v;
}

- (NSString *)stagedBootargs
{
	__block NSString *s;
	dispatch_sync(_ioQueue, ^{ s = [self->_stagedBootargs copy]; });
	return s;
}

- (NSString *)lastError
{
	__block NSString *s;
	dispatch_sync(_ioQueue, ^{ s = [self->_lastError copy]; });
	return s;
}

- (struct ann_settings_state)currentState
{
	__block struct ann_settings_state copy;
	dispatch_sync(_ioQueue, ^{ copy = self->_state; });
	return copy;
}

- (int32_t)valueForID:(enum ann_setting_id)settingID
{
	__block int32_t v = 0;
	dispatch_sync(_ioQueue, ^{
		if ((unsigned)settingID < ANN_SET_COUNT) {
			v = self->_state.values[settingID];
		}
	});
	return v;
}

- (struct ann_island_rect)currentIsland
{
	__block struct ann_island_rect rect;
	dispatch_sync(_ioQueue, ^{
		ann_settings_get_island(&self->_state, &rect);
	});
	return rect;
}

- (struct ann_fod_config)currentFOD
{
	__block struct ann_fod_config cfg;
	dispatch_sync(_ioQueue, ^{
		ann_settings_get_fod(&self->_state, &cfg);
	});
	return cfg;
}

- (BOOL)hasPendingRebootBootargs:(NSString *)activeBootargs
{
	__block struct ann_settings_state st;
	__block BOOL edited = NO;
	dispatch_sync(_ioQueue, ^{
		st = self->_state;
		edited = self->_bootargsEditedInSession;
	});
	NSString *paddedActive = [NSString stringWithFormat:@" %@ ", activeBootargs ?: @""];

	for (size_t i = 0; i < ann_settings_count(); i++) {
		const struct ann_setting_desc *d = ann_settings_desc((enum ann_setting_id)i);
		if (d == NULL || d->delivery != ANN_DELIV_BOOT_ARG || d->target_name == NULL) {
			continue;
		}
		int32_t want = st.values[i];
		/*
		 * Only keys with a non-default NVRAM override (or explicitly reset in this session)
		 * require a reboot; default keys never emit NVRAM tokens and must not trigger a
		 * false banner against host/loader command-line boot-args.
		 */
		if (want == d->default_val && !edited) {
			continue;
		}
		NSString *prefix = [NSString stringWithFormat:@" %s=", d->target_name];
		NSRange r = [paddedActive rangeOfString:prefix options:NSBackwardsSearch];
		int32_t booted = d->default_val;
		if (r.location != NSNotFound) {
			NSUInteger valStart = NSMaxRange(r);
			NSRange sp = [paddedActive rangeOfString:@" "
			                                 options:0
			                                   range:NSMakeRange(valStart, paddedActive.length - valStart)];
			NSUInteger valEnd = (sp.location != NSNotFound) ? sp.location : paddedActive.length;
			NSString *vstr = [paddedActive substringWithRange:NSMakeRange(valStart, valEnd - valStart)];
			int32_t parsed = 0;
			if (ann_parse_int32(vstr.UTF8String, &parsed)) {
				booted = parsed;
			}
		}
		if (want != booted) {
			return YES;
		}
	}
	return NO;
}

- (AnnibaleTelemetry *)readLiveTelemetry
{
	AnnibaleTelemetry *t = [[AnnibaleTelemetry alloc] init];
	int32_t v = 0;

	if (read_sysctl_int("kern.annibale.battery_present", &v)) t.batteryPresent = (v != 0);
	if (read_sysctl_int("kern.annibale.battery_soc", &v)) t.socPct = v;
	if (read_sysctl_int("kern.annibale.battery_voltage_mv", &v)) t.voltageMv = v;
	if (read_sysctl_int("kern.annibale.battery_current_ma", &v)) t.currentMa = v;
	if (read_sysctl_int("kern.annibale.battery_temperature_c", &v)) t.tempC = v;
	if (read_sysctl_int("kern.annibale.battery_charger_present", &v)) t.chargerPresent = (v != 0);
	if (read_sysctl_int("kern.annibale.battery_charging", &v)) t.charging = (v != 0);
	if (read_sysctl_int("kern.annibale.battery_charger_action", &v)) t.chargerAction = v;
	if (read_sysctl_int("kern.annibale.battery_cycles", &v)) t.cycles = v;
	if (read_sysctl_int("kern.annibale.battery_full_uah", &v)) t.fullUah = v;
	if (read_sysctl_int("kern.annibale.battery_design_uah", &v)) t.designUah = v;
	if (read_sysctl_int("kern.annibale.battery_only", &v)) {
		t.batteryOnlyValid = YES;
		t.batteryOnly = (v != 0);
	}
	if (read_sysctl_int("kern.annibale.fb_overlay", &v)) t.fbOverlay = v;
	if (read_sysctl_int("kern.annibale.fb_still", &v)) t.fbStill = v;

	t.chargerStateText = read_sysctl_string("kern.annibale.charger_state");
	t.backlightCapText = read_sysctl_string("kern.annibale.bl_nits_cap");
	t.activeBootargs = read_sysctl_string("kern.bootargs");
	return t;
}

/* Executes one request line against annibale-settingsd on _ioQueue. */
- (nullable NSString *)sendCommandLocked:(NSString *)command errorOut:(NSString * _Nullable * _Nullable)errOut
{
	int fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0) {
		if (errOut != NULL) *errOut = [NSString stringWithFormat:@"套接字创建失败 (%d)", errno];
		return nil;
	}
	struct timeval tv_rcv = { .tv_sec = 5, .tv_usec = 0 };
	struct timeval tv_snd = { .tv_sec = 2, .tv_usec = 0 };
	(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv_rcv, sizeof(tv_rcv));
	(void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv_snd, sizeof(tv_snd));

	struct sockaddr_un addr;
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", ANN_SETTINGS_SOCK_DEFAULT);
	addr.sun_len = (unsigned char)sizeof(addr);

	if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
		int e = errno;
		close(fd);
		_daemonConnected = NO;
		if (errOut != NULL) *errOut = [NSString stringWithFormat:@"未连接到控制服务 (%d)", e];
		return nil;
	}

	NSString *wire = [command stringByAppendingString:@"\n"];
	const char *bytes = wire.UTF8String;
	size_t len = bytes != NULL ? strlen(bytes) : 0;
	size_t off = 0;
	while (off < len) {
		ssize_t w = write(fd, bytes + off, len - off);
		if (w <= 0) {
			int e = errno;
			close(fd);
			_daemonConnected = NO;
			if (errOut != NULL) *errOut = [NSString stringWithFormat:@"发送失败 (%d)", e];
			return nil;
		}
		off += (size_t)w;
	}

	NSMutableData *buf = [NSMutableData dataWithCapacity:1024];
	char chunk[512];
	for (;;) {
		ssize_t r = read(fd, chunk, sizeof(chunk));
		if (r < 0) {
			if (errno == EINTR) continue;
			int e = errno;
			close(fd);
			_daemonConnected = NO;
			if (errOut != NULL) *errOut = [NSString stringWithFormat:@"读取响应失败 (%d)", e];
			return nil;
		}
		if (r == 0) {
			break;
		}
		[buf appendBytes:chunk length:(NSUInteger)r];
		if (buf.length >= 16384) {
			break;
		}
	}
	close(fd);
	_daemonConnected = YES;
	NSString *resp = [[NSString alloc] initWithData:buf encoding:NSUTF8StringEncoding];
	return resp ?: @"";
}

- (void)syncBootargsLocked
{
	char ba[ANN_BOOTARGS_MAX_LEN + 1];
	if (ann_settings_build_bootargs(&_state, ba, sizeof(ba)) >= 0) {
		_stagedBootargs = [NSString stringWithUTF8String:ba] ?: @"";
	} else {
		_stagedBootargs = @"";
	}
}

- (void)refreshAllWithCompletion:(void (^)(BOOL connected))completion
{
	dispatch_async(_ioQueue, ^{
		NSString *err = nil;
		NSString *resp = [self sendCommandLocked:@"GET_ALL" errorOut:&err];
		if (resp != nil && [resp hasPrefix:@"OK\n"]) {
			struct ann_settings_state fresh;
			ann_settings_init_defaults(&fresh);
			NSString *bootargs = @"";
			NSArray<NSString *> *lines = [resp componentsSeparatedByString:@"\n"];
			for (NSString *line in lines) {
				if ([line hasPrefix:@"SET "]) {
					NSString *body = [line substringFromIndex:4];
					NSRange eq = [body rangeOfString:@"="];
					if (eq.location != NSNotFound) {
						NSString *k = [body substringToIndex:eq.location];
						NSString *vs = [body substringFromIndex:eq.location + 1];
						const struct ann_setting_desc *d = ann_settings_find(k.UTF8String);
						int32_t val = 0;
						if (d != NULL && ann_parse_int32(vs.UTF8String, &val) &&
						    ann_setting_value_valid(d, val)) {
							fresh.values[d->id] = val;
						}
					}
				} else if ([line hasPrefix:@"BOOTARGS "]) {
					bootargs = [line substringFromIndex:9];
				}
			}
			self->_state = fresh;
			self->_stagedBootargs = bootargs;
			self->_lastError = nil;
		} else {
			/* Fallback: read persisted plist & live sysctls in read-only mode. */
			(void)ann_settings_load_plist(ANN_SETTINGS_PLIST_DEFAULT, &self->_state);
			for (size_t i = 0; i < ANN_SET_COUNT; i++) {
				const struct ann_setting_desc *d = ann_settings_desc((enum ann_setting_id)i);
				if (d != NULL && d->delivery == ANN_DELIV_SYSCTL_INT && d->target_name != NULL) {
					int32_t live = 0;
					if (read_sysctl_int(d->target_name, &live) && ann_setting_value_valid(d, live)) {
						self->_state.values[i] = live;
					}
				}
			}
			[self syncBootargsLocked];
			self->_lastError = err;
		}
		BOOL conn = self->_daemonConnected;
		if (completion != nil) {
			dispatch_async(dispatch_get_main_queue(), ^{
				completion(conn);
			});
		}
	});
}

- (void)setSettingID:(enum ann_setting_id)settingID
               value:(int32_t)value
          completion:(AnnibaleActionCompletion)completion
{
	const struct ann_setting_desc *desc = ann_settings_desc(settingID);
	if (desc == NULL) {
		if (completion != nil) {
			completion(NO, NO, NO, @"无效配置项");
		}
		return;
	}
	NSString *cmd = [NSString stringWithFormat:@"SET %s %d", desc->key, value];
	dispatch_async(_ioQueue, ^{
		NSString *err = nil;
		NSString *resp = [self sendCommandLocked:cmd errorOut:&err];
		BOOL ok = (resp != nil && [resp hasPrefix:@"OK "]);
		int applied = 0, reboot = 0, rc = 0;
		if (ok) {
			const char *cstr = resp.UTF8String;
			(void)parse_kv_int(cstr, "applied=", &applied);
			(void)parse_kv_int(cstr, "reboot=", &reboot);
			(void)parse_kv_int(cstr, "rc=", &rc);
			(void)ann_settings_set_value(&self->_state, settingID, value);
			if (desc->delivery == ANN_DELIV_BOOT_ARG) {
				self->_bootargsEditedInSession = YES;
			}
			[self syncBootargsLocked];
			self->_lastError = nil;
		} else {
			self->_lastError = err ?: resp;
		}
		NSString *msg = ok ? nil : (self->_lastError ?: @"写入失败");
		if (ok && !applied && !reboot && (rc == ENOENT || rc == ENOTSUP || rc == EOPNOTSUPP)) {
			msg = @"已保存配置，当前内核版本暂不支持即时生效";
		} else if (ok && !applied && rc != 0) {
			ok = NO;
			msg = [NSString stringWithFormat:@"内核应用失败 (%d)", rc];
		}
		if (completion != nil) {
			dispatch_async(dispatch_get_main_queue(), ^{
				completion(ok, applied != 0, reboot != 0, msg);
			});
		}
	});
}

- (void)setIsland:(struct ann_island_rect)rect
       completion:(AnnibaleActionCompletion)completion
{
	ann_island_rect_normalize(&rect);
	NSString *cmd = [NSString stringWithFormat:@"SET_ISLAND %d %d %d %d %d %d",
	    rect.enabled, rect.x, rect.y, rect.w, rect.h, rect.r];
	dispatch_async(_ioQueue, ^{
		NSString *err = nil;
		NSString *resp = [self sendCommandLocked:cmd errorOut:&err];
		BOOL ok = (resp != nil && [resp hasPrefix:@"OK "]);
		int applied = 0, rc = 0;
		if (ok) {
			const char *cstr = resp.UTF8String;
			(void)parse_kv_int(cstr, "applied=", &applied);
			(void)parse_kv_int(cstr, "rc=", &rc);
			(void)ann_settings_set_island(&self->_state, &rect);
			self->_lastError = nil;
		} else {
			self->_lastError = err ?: resp;
		}
		NSString *msg = ok ? nil : (self->_lastError ?: @"更新遮罩失败");
		if (ok && !applied && (rc == ENOENT || rc == ENOTSUP || rc == EOPNOTSUPP)) {
			msg = @"已保存坐标，升级支持运行时岛遮罩的内核后立即生效";
		} else if (ok && !applied && rc != 0) {
			ok = NO;
			msg = [NSString stringWithFormat:@"遮罩应用失败 (%d)", rc];
		}
		if (completion != nil) {
			dispatch_async(dispatch_get_main_queue(), ^{
				completion(ok, applied != 0, NO, msg);
			});
		}
	});
}

- (void)setFOD:(struct ann_fod_config)cfg
    completion:(AnnibaleActionCompletion)completion
{
	NSString *cmd = [NSString stringWithFormat:@"SET_FOD %u %u %u %u",
	    cfg.style, cfg.scale_pct, cfg.opacity_pct, cfg.color_preset];
	dispatch_async(_ioQueue, ^{
		NSString *err = nil;
		NSString *resp = [self sendCommandLocked:cmd errorOut:&err];
		BOOL ok = (resp != nil && [resp hasPrefix:@"OK "]);
		int applied = 0;
		if (ok) {
			(void)parse_kv_int(resp.UTF8String, "applied=", &applied);
			(void)ann_settings_set_fod(&self->_state, &cfg);
			self->_lastError = nil;
		} else {
			self->_lastError = err ?: resp;
		}
		NSString *msg = ok ? nil : (self->_lastError ?: @"更新样式失败");
		if (completion != nil) {
			dispatch_async(dispatch_get_main_queue(), ^{
				completion(ok, applied != 0, NO, msg);
			});
		}
	});
}

- (void)resetGroup:(enum ann_setting_group)group
        completion:(AnnibaleActionCompletion)completion
{
	const char *gname = ann_group_name(group);
	if (gname == NULL) {
		if (completion != nil) completion(NO, NO, NO, @"无效分组");
		return;
	}
	NSString *cmd = [NSString stringWithFormat:@"RESET_GROUP %s", gname];
	dispatch_async(_ioQueue, ^{
		NSString *err = nil;
		NSString *resp = [self sendCommandLocked:cmd errorOut:&err];
		BOOL ok = (resp != nil && [resp hasPrefix:@"OK"]);
		if (ok) {
			BOOL hadStaged = (self->_stagedBootargs.length > 0);
			ann_settings_reset_group(&self->_state, group);
			[self syncBootargsLocked];
			if (hadStaged && (group == ANN_GROUP_GENERAL || group == ANN_GROUP_DEVELOPER)) {
				self->_bootargsEditedInSession = YES;
			}
			self->_lastError = nil;
		} else {
			self->_lastError = err ?: resp;
		}
		NSString *msg = ok ? nil : (self->_lastError ?: @"重置失败");
		if (completion != nil) {
			dispatch_async(dispatch_get_main_queue(), ^{
				completion(ok, ok, NO, msg);
			});
		}
	});
}

- (void)resetAllWithCompletion:(AnnibaleActionCompletion)completion
{
	dispatch_async(_ioQueue, ^{
		NSString *err = nil;
		NSString *resp = [self sendCommandLocked:@"RESET_ALL" errorOut:&err];
		BOOL ok = (resp != nil && [resp hasPrefix:@"OK"]);
		if (ok) {
			BOOL hadStaged = (self->_stagedBootargs.length > 0);
			ann_settings_init_defaults(&self->_state);
			[self syncBootargsLocked];
			if (hadStaged) {
				self->_bootargsEditedInSession = YES;
			}
			self->_lastError = nil;
		} else {
			self->_lastError = err ?: resp;
		}
		NSString *msg = ok ? nil : (self->_lastError ?: @"全部重置失败");
		if (completion != nil) {
			dispatch_async(dispatch_get_main_queue(), ^{
				completion(ok, ok, NO, msg);
			});
		}
	});
}

- (void)exportDiagnosticWithCompletion:(AnnibaleDiagCompletion)completion
{
	dispatch_async(_ioQueue, ^{
		AnnibaleDiagExportResult *res = [[AnnibaleDiagExportResult alloc] init];
		res.path = @"";
		NSString *err = nil;
		NSString *resp = [self sendCommandLocked:@"EXPORT_DIAG" errorOut:&err];
		if (resp != nil && [resp hasPrefix:@"OK "]) {
			const char *cstr = resp.UTF8String;
			const char *p = strstr(cstr, "path=");
			if (p != NULL) {
				p += 5;
				const char *end = strpbrk(p, " \r\n");
				size_t plen = (end != NULL) ? (size_t)(end - p) : strlen(p);
				res.path = [[NSString alloc] initWithBytes:p length:plen encoding:NSUTF8StringEncoding] ?: @"";
			}
			int bytes = 0, red = 0, mac = 0, ip = 0, sec = 0, pred = 0, tel = 0, trunc = 0;
			(void)parse_kv_int(cstr, "bytes=", &bytes);
			(void)parse_kv_int(cstr, "redacted=", &red);
			(void)parse_kv_int(cstr, "mac=", &mac);
			(void)parse_kv_int(cstr, "ip=", &ip);
			(void)parse_kv_int(cstr, "secret=", &sec);
			(void)parse_kv_int(cstr, "path_red=", &pred);
			(void)parse_kv_int(cstr, "telecom=", &tel);
			(void)parse_kv_int(cstr, "truncated=", &trunc);
			res.bytes = (bytes > 0) ? (NSUInteger)bytes : 0;
			res.redactedTotal = (red > 0) ? (uint32_t)red : 0;
			res.redactedMac = (mac > 0) ? (uint32_t)mac : 0;
			res.redactedIp = (ip > 0) ? (uint32_t)ip : 0;
			res.redactedSecret = (sec > 0) ? (uint32_t)sec : 0;
			res.redactedPath = (pred > 0) ? (uint32_t)pred : 0;
			res.redactedTelecom = (tel > 0) ? (uint32_t)tel : 0;
			res.truncated = (trunc != 0);
			if (res.path.length > 0) {
				NSError *readErr = nil;
				res.content = [NSString stringWithContentsOfFile:res.path
				                                        encoding:NSUTF8StringEncoding
				                                           error:&readErr];
				if (res.content == nil && readErr != nil) {
					res.errorMessage = readErr.localizedDescription;
				}
			}
			res.ok = (res.content != nil);
			if (!res.ok && res.errorMessage == nil) {
				res.errorMessage = @"无法读取脱敏诊断文件";
			}
			self->_lastError = res.ok ? nil : res.errorMessage;
		} else {
			res.ok = NO;
			res.errorMessage = err ?: (resp ?: @"导出诊断报告失败");
			self->_lastError = res.errorMessage;
		}
		if (completion != nil) {
			dispatch_async(dispatch_get_main_queue(), ^{
				completion(res);
			});
		}
	});
}

@end
