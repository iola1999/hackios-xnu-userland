/*
 * libannibale-mescal.dylib: forward the weather FairPlay (Mescal) request
 * signature to the local sapd, for iOS 26.6.2 (23G90) on the K90.
 *
 * Loaded by the kernel exec_inject list (etc/inject.conf) into Weather,
 * WeatherWidget and com.apple.weatherkit.authservice only, when the package is
 * built with MESCAL=1. The constructor does nothing in any other program.
 * Authorised by AGENTS.md section 6 (the 2026-12-25 weather exception); scope is
 * the signature only. It does not touch activation, authentication, carrier
 * bundle signature checks, certificate attributes or the FairPlay device type,
 * and it is injected into no other process.
 *
 * Mechanism (see docs/plan/2026-12-20-s12-mescal-forwarding-design.md section 11
 * for the disassembly this rests on). The weather signing path is Swift:
 * WeatherDaemon's WDSJWTMescalSigner.sign(data:bundleIdentifier:) -> Promise<Data>
 * is called from inside WeatherDaemon, so neither method_setImplementation nor a
 * dyld interpose can reach it. The one in-process seam is rewriting the function
 * entry, the mechanism AGENTS.md section 6 already authorises for CommCenter.
 * The entry is rewritten (mescal_patch.c) to branch to an ABI-preserving shim.
 * The shim reads the request bytes out of the Foundation.Data argument, forwards
 * them to sapd (mescal_sapd.c), wraps sapd's signature in a resolved
 * Promise<Data> and returns it; on any failure it jumps to the saved original.
 *
 * ABI the forward return rests on, read from the 23G90 disassembly (addresses in
 * the design doc):
 *   - argument data is a borrowed Foundation.Data in x0:x1 (the raw JSON token
 *     request body, e.g. {"bundleId":"com.apple.weather"}); its bytes are read
 *     with Data._bridgeToObjectiveC() (borrows self, returns a +1 NSData).
 *   - WDSJWTMescalSigner.sign's async body (0x1b857ba5c) hashes data with
 *     CryptoKit.Insecure.SHA1 into a 20-byte digest before calling
 *     AMSMescal.signature(fromData:type:bag:) (type=1 -> sapVersion=200), and
 *     AMSMescalFairPlay passes those 20 digest bytes straight into FairPlay
 *     SAPSign. Because hooking sign's entry skips that closure, mescal_on_sign
 *     computes CC_SHA1 over the input bytes and sends the 20-byte digest to sapd.
 *   - the result Data is built from a CFData with
 *     Data._unconditionallyBridgeFromObjectiveC(_:) (NSData* in x0 -> Data in
 *     x0:x1, no metatype input, does not consume the argument).
 *   - Promise.__allocating_init(value:) takes the value by pointer in x0 and the
 *     Promise<Data> class metadata in x20 (the Swift self register), consumes the
 *     value, and returns a +1 Promise in x0. The class metadata comes from the
 *     generic accessor $s13TeaFoundation7PromiseCMa(request, Data metadata).
 *   - sign borrows data: the original retains it before capturing it, so the
 *     success path, which skips the original, must not release it.
 * tools/tests/test-mescal-promise.py runs this return path against the host's
 * TeaFoundation. When sapd is unreachable or a symbol is missing, the shim jumps
 * to the original.
 */
#import <Foundation/Foundation.h>

#include <CommonCrypto/CommonDigest.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <ptrauth.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include "mescal_patch.h"
#include "mescal_sapd.h"

/* sapd's loopback port. The host test overrides it to use a free port. */
#ifndef MESCAL_SAPD_PORT
#define MESCAL_SAPD_PORT 8099u
#endif

/* Swift symbols (dlsym drops the leading underscore), all confirmed on 23G90. */
static const char kSignSymbol[] =
    "$s13WeatherDaemon18WDSJWTMescalSignerC4sign4data16bundleIdentifier"
    "13TeaFoundation7PromiseCy0J04DataVGAL_SStKF";
static const char kDataToNSData[] = "$s10Foundation4DataV19_bridgeToObjectiveCSo6NSDataCyF";
static const char kDataFromNSData[] =
    "$s10Foundation4DataV36_unconditionallyBridgeFromObjectiveCyACSo6NSDataCSgFZ";
static const char kDataMetadata[] = "$s10Foundation4DataVN";
static const char kPromiseAccessor[] = "$s13TeaFoundation7PromiseCMa";
static const char kPromiseValueInit[] = "$s13TeaFoundation7PromiseC5valueACyxGx_tcfC";

/* A Foundation.Data value is two machine words. */
struct mescal_data16 {
	uint64_t w0;
	uint64_t w1;
};

/* What a Swift metadata accessor returns: the metadata and its completion state. */
struct mescal_metadata {
	const void *type;
	uint64_t state;
};

static void *(*fn_data_to_nsdata)(uint64_t, uint64_t);
static struct mescal_data16 (*fn_data_from_nsdata)(void *);
static struct mescal_metadata (*fn_promise_type)(uint64_t, const void *);
static const void *g_data_metadata;
static void *g_promise_init; /* as dlsym returned it: signed with IA, zero discriminator */
void *mescal_trampoline_ptr; /* read by the mescal_entry_shim */

extern void mescal_entry_shim(void);
extern void *mescal_make_promise(void *value, const void *promise_type, void *init);

static void
mescal_say(const char *format, ...)
{
	char line[512];
	va_list ap;
	int saved = errno;
	va_start(ap, format);
	int n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 1)
		n = (int)sizeof(line) - 1;
	if (n > 0 && line[n - 1] == '\n') {
		line[n - 1] = '\0';
		if (sysctlbyname("kern.annibale.say", NULL, NULL, line, (size_t)n) == 0) {
			errno = saved;
			return;
		}
		line[n - 1] = '\n';
	}
	if (n > 0)
		(void)write(2, line, (size_t)n);
	errno = saved;
}

/* ----- production memory ops for the patch installer ----- */

static int
op_protect(uint64_t addr, size_t size, int writable)
{
	vm_prot_t prot = writable ? (VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY)
	                          : (VM_PROT_READ | VM_PROT_EXECUTE);
	kern_return_t kr = vm_protect(mach_task_self(), (vm_address_t)addr,
	                              (vm_size_t)size, FALSE, prot);
	return kr == KERN_SUCCESS ? 0 : -1;
}

static int
op_read(uint64_t addr, void *buf, size_t size)
{
	memcpy(buf, (const void *)(uintptr_t)addr, size);
	return 0;
}

static int
op_write(uint64_t addr, const void *buf, size_t size)
{
	memcpy((void *)(uintptr_t)addr, buf, size);
	return 0;
}

static const mescal_mem_ops kOps = { op_protect, op_read, op_write };

/*
 * Per-call handler. Returns a resolved Promise<Data> built from sapd's signature
 * on success, or NULL to make the shim run the original. data0:data1 are the
 * borrowed Foundation.Data argument. bundle0:bundle1 and selfptr are logged for
 * the record and not dereferenced.
 */
void *
mescal_on_sign(uint64_t data0, uint64_t data1, uint64_t bundle0,
               uint64_t bundle1, uint64_t selfptr)
{
	(void)bundle0;
	(void)bundle1;
	(void)selfptr;

	static int once;
	if (__atomic_exchange_n(&once, 1, __ATOMIC_RELAXED) == 0)
		mescal_say("annibale: mescal: hook live; forwarding SHA-1 digest to sapd:%u\n",
		           MESCAL_SAPD_PORT);

	if (fn_data_to_nsdata == NULL || fn_data_from_nsdata == NULL ||
	    fn_promise_type == NULL || g_data_metadata == NULL || g_promise_init == NULL)
		return NULL;

	void *nsdata = fn_data_to_nsdata(data0, data1); /* +1 */
	if (nsdata == NULL)
		return NULL;
	const void *bytes = CFDataGetBytePtr((CFDataRef)nsdata);
	CFIndex len = CFDataGetLength((CFDataRef)nsdata);

	unsigned char digest[CC_SHA1_DIGEST_LENGTH];
	void *sig = NULL;
	size_t siglen = 0;
	int rc = -1;
	if (bytes != NULL && len > 0 && (uint64_t)len <= UINT32_MAX) {
		(void)CC_SHA1(bytes, (CC_LONG)len, digest);
		rc = mescal_sapd_sign(MESCAL_SAPD_PORT, digest, sizeof(digest), &sig, &siglen, 0);
	}
	CFRelease(nsdata);
	if (rc != 0) {
		mescal_say("annibale: mescal: fallback on %ld bytes (rc=%d)\n", (long)len, rc);
		return NULL;
	}

	CFDataRef cf = CFDataCreate(NULL, (const UInt8 *)sig, (CFIndex)siglen);
	free(sig);
	if (cf == NULL)
		return NULL;
	struct mescal_data16 value = fn_data_from_nsdata((void *)cf);
	CFRelease(cf);

	/* Request 0 asks for complete metadata and blocks until it is. */
	const void *promise_type = fn_promise_type(0, g_data_metadata).type;
	void *promise = mescal_make_promise(&value, promise_type, g_promise_init);
	mescal_say("annibale: mescal: signed %ld -> 20 (sha1) -> %zu bytes, promise=%p\n",
	           (long)len, siglen, promise);
	return promise;
}

/*
 * ABI-preserving entry shim. The rewritten entry branches here with sign's exact
 * register state: x0,x1 = data, x2,x3 = bundleIdentifier, x20 = self, x30 =
 * caller. Call the handler. If it returns a Promise, restore x30 and the stack
 * and return the Promise to sign's caller (the original never runs). If it
 * returns NULL, restore the inputs and jump to the trampoline so the original
 * runs from its true start with an untouched frame.
 */
__asm__(
    ".text\n"
    ".p2align 2\n"
    ".globl _mescal_entry_shim\n"
    "_mescal_entry_shim:\n"
    "    sub  sp, sp, #0x40\n"
    "    stp  x0, x1, [sp, #0x00]\n"
    "    stp  x2, x3, [sp, #0x10]\n"
    "    stp  x20, x30, [sp, #0x20]\n"
    "    mov  x4, x20\n"
    "    bl   _mescal_on_sign\n"
    "    cbz  x0, 1f\n"
    "    ldr  x30, [sp, #0x28]\n"
    "    add  sp, sp, #0x40\n"
    "    ret\n"
    "1:\n"
    "    ldp  x0, x1, [sp, #0x00]\n"
    "    ldp  x2, x3, [sp, #0x10]\n"
    "    ldp  x20, x30, [sp, #0x20]\n"
    "    add  sp, sp, #0x40\n"
    "    adrp x16, _mescal_trampoline_ptr@PAGE\n"
    "    add  x16, x16, _mescal_trampoline_ptr@PAGEOFF\n"
    "    ldr  x16, [x16]\n"
    "    br   x16\n");

/*
 * Call Promise<Data>.__allocating_init(value:). C cannot set x20, the Swift self
 * register, so this moves the class metadata there; the value pointer is already
 * in x0. x2 is the pointer dlsym signed, hence the authenticated call.
 */
__asm__(
    ".text\n"
    ".p2align 2\n"
    ".globl _mescal_make_promise\n"
    "_mescal_make_promise:\n"
    "    pacibsp\n"
    "    stp  x20, x19, [sp, #-0x20]!\n"
    "    stp  x29, x30, [sp, #0x10]\n"
    "    add  x29, sp, #0x10\n"
    "    mov  x20, x1\n"
    "    blraaz x2\n"
    "    ldp  x29, x30, [sp, #0x10]\n"
    "    ldp  x20, x19, [sp], #0x20\n"
    "    retab\n");

/* Resolve the forward-return symbols; any miss leaves the handler to fall back. */
static void
mescal_resolve_swift(void)
{
	fn_data_to_nsdata = (void *(*)(uint64_t, uint64_t))dlsym(RTLD_DEFAULT, kDataToNSData);
	fn_data_from_nsdata = (struct mescal_data16 (*)(void *))dlsym(RTLD_DEFAULT, kDataFromNSData);
	fn_promise_type = (struct mescal_metadata (*)(uint64_t, const void *))
	    dlsym(RTLD_DEFAULT, kPromiseAccessor);
	g_data_metadata = dlsym(RTLD_DEFAULT, kDataMetadata);
	g_promise_init = dlsym(RTLD_DEFAULT, kPromiseValueInit);
	mescal_say("annibale: mescal: symbols to_ns=%p from_ns=%p data_md=%p promise_md=%p promise=%p\n",
	           (void *)fn_data_to_nsdata, (void *)fn_data_from_nsdata, g_data_metadata,
	           (void *)fn_promise_type, g_promise_init);
}

static int
mescal_process_wanted(const char *name)
{
	return name != NULL &&
	    (strcmp(name, "Weather") == 0 ||
	     strcmp(name, "WeatherWidget") == 0 ||
	     strcmp(name, "com.apple.weatherkit.authservice") == 0);
}

__attribute__((constructor))
static void
mescal_init(void)
{
	const char *name = getprogname();
	if (!mescal_process_wanted(name))
		return;
	if (access("/private/var/annibale-settings/mescal.disabled", F_OK) == 0) {
		mescal_say("annibale: mescal: disabled via annibale-settings; original untouched\n");
		return;
	}
	mescal_say("annibale: mescal: constructor in %s pid=%d\n", name, (int)getpid());

	void *sym = dlsym(RTLD_DEFAULT, kSignSymbol);
	if (sym == NULL) {
		mescal_say("annibale: mescal: WDSJWTMescalSigner.sign not found; no patch\n");
		return;
	}
	mescal_resolve_swift();

	size_t page = (size_t)getpagesize();
	void *tramp = mmap(NULL, page, PROT_READ | PROT_WRITE | PROT_EXEC,
	                   MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
	if (tramp == MAP_FAILED)
		tramp = mmap(NULL, page, PROT_READ | PROT_WRITE | PROT_EXEC,
		             MAP_PRIVATE | MAP_ANON, -1, 0);
	if (tramp == MAP_FAILED) {
		mescal_say("annibale: mescal: trampoline mmap failed errno=%d; no patch\n", errno);
		return;
	}

	/* Patched and branched to as plain addresses, so drop any pointer signature. */
	sym = ptrauth_strip(sym, ptrauth_key_function_pointer);
	void *shim = ptrauth_strip((void *)mescal_entry_shim, ptrauth_key_function_pointer);
	int rc = mescal_install_entry_hook(&kOps, (uint64_t)(uintptr_t)sym,
	                                    (uint64_t)(uintptr_t)shim,
	                                    (uint64_t)(uintptr_t)tramp, tramp,
	                                    MESCAL_TRAMPOLINE_BYTES, page);
	if (rc != 0) {
		mescal_say("annibale: mescal: entry hook refused rc=%d; original untouched\n", rc);
		munmap(tramp, page);
		return;
	}
	__atomic_store_n(&mescal_trampoline_ptr, tramp, __ATOMIC_RELEASE);
	sys_icache_invalidate(tramp, MESCAL_TRAMPOLINE_BYTES);
	sys_icache_invalidate(sym, MESCAL_PATCH_BYTES);
	mescal_say("annibale: mescal: entry hook installed at %p (trampoline %p)\n", sym, tramp);
}
