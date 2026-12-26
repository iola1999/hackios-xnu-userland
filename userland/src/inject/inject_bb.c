/*
 * libannibale-bb.dylib: CommCenter baseband bring-up hooks for iOS 26.6.2 (23G90) on the K90.
 *
 * Loaded into CommCenter by the kernel's exec_inject list (etc/inject.conf, see src/boot/init.c).
 * The constructor does nothing in any other program. Three changes, all fail-closed:
 *
 * 1. capabilities::ct::supportedPDPContextCount() 10 -> 4. The function in libTelephonyCapabilities.dylib
 *    (DSC VA 0x1cde14468) caches its value behind a __cxa_guard byte, and its body also relies on library
 *    static state that is not ready while dyld initializers run, so the override lands lazily: the first
 *    hook invocation at runtime resolves the getter by dlsym and takes the direct-write path for this
 *    item (value and guard bit written together, replicating the store-then-release order of its own
 *    initializer), because calling the original from this library crashes inside its body at both
 *    constructor time and first-hook time. No getter symbol is interposed (flat namespace cannot see it).
 * 2. AP media stack. IMSConfig dictionaries get Media/VoiceOnAP/EnableAPOnlyMode=true,
 *    Internal/UseAPMediaStack=true and Internal/AllowRTPStackHandover=false, applied by
 *    interposing CFPropertyListCreateWithData, CFPropertyListCreateWithStream and
 *    CarrierBundleUtilities' dictAfterMergingPlistsAtPath (the last in inject_bb_cxx.cpp, x8 sret).
 *    sd::IMSSubscriberConfigInterface::shouldUseAPMediaStack is interposed to return true for
 *    every non-CS query. The RTPManager alias below covers the remaining path: on LTE with no
 *    active call, IPTelephonyManager computes toAP=false and asks RTPManager for a Baseband stack
 *    controller, which would drive an Apple QMI MS 0x52 bind the modem does not answer. The alias points
 *    m_controllers[Baseband] at the AVCRTPStackController object, serialized on ims::getQueue().
 * 3. capabilities::radio::getPacketFilteringVersion() (DSC VA 0x1cde144e4) cached 32-bit value -> 0, same mechanism as item 1.
 *    The dormancy driver takes its no-op branch at version 0 instead of sending Apple WDS packet-filter requests.
 * IMSConfig patching is suspended while VerifyCarrierBundleSignature runs on the calling thread
 * (thread-local depth maintained by the C++ wrappers): that verification re-reads carrier plists
 * through the interposed CFPropertyListCreateWithStream, and a patched dictionary would make the
 * signature check fail. Every prologue decode below refuses on any byte mismatch, and the constructor
 * announces each step through kern.annibale.say so a load-time failure leaves a last line behind.
 *
 * bb_patch_ims_config_plist takes ownership of one owned (+1) plist reference and returns one owned
 * (+1) reference: the input itself when nothing was patched, a patched mutable copy otherwise.
 */
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef ANNIBALE_BB_HOST_TEST
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach/mach_init.h>
#include <mach/vm_map.h>
#include <mach/vm_prot.h>
#include <ptrauth.h>
#include <sys/sysctl.h>
#include <unistd.h>

typedef kern_return_t bb_kern_return_t;
typedef vm_address_t bb_address_t;
typedef vm_size_t bb_size_t;
typedef vm_prot_t bb_prot_t;
#else
typedef int bb_kern_return_t;
typedef uint64_t bb_address_t;
typedef uint64_t bb_size_t;
typedef int bb_prot_t;
#define KERN_SUCCESS 0
#define VM_PROT_READ 0x1
#define VM_PROT_WRITE 0x2
#define VM_PROT_COPY 0x4

typedef long CFIndex;
typedef unsigned long CFTypeID;
typedef const void *CFTypeRef;
typedef const void *CFAllocatorRef;
typedef const char *CFStringRef;
typedef struct bb_mock_obj bb_mock_obj_t;
typedef const bb_mock_obj_t *CFDictionaryRef;
typedef bb_mock_obj_t *CFMutableDictionaryRef;
typedef const void *CFDataRef;
typedef const void *CFReadStreamRef;
typedef unsigned long CFOptionFlags;
typedef long CFPropertyListFormat;
typedef const void *CFErrorRef;

struct bb_mock_obj {
	int kind; /* 1 dictionary, 2 boolean */
	int refs;
	int boolean;
	struct {
		const char *key;
		bb_mock_obj_t *val;
	} *pairs;
	size_t npairs;
	size_t cap;
};

static bb_mock_obj_t bb_mock_bool_true = { 2, 0, 1, NULL, 0, 0 };
static bb_mock_obj_t bb_mock_bool_false = { 2, 0, 0, NULL, 0, 0 };
static const int bb_mock_key_callbacks = 0;
static const int bb_mock_val_callbacks = 0;

CFStringRef bb_mock_intern(const char *text);
CFTypeID CFGetTypeID(CFTypeRef object);
CFTypeID CFDictionaryGetTypeID(void);
CFTypeRef CFDictionaryGetValue(CFDictionaryRef dict, CFStringRef key);
CFMutableDictionaryRef CFDictionaryCreateMutableCopy(CFAllocatorRef alloc, CFIndex cap, CFDictionaryRef dict);
CFMutableDictionaryRef CFDictionaryCreateMutable(CFAllocatorRef alloc, CFIndex cap, const void *key_callbacks,
    const void *val_callbacks);
void CFDictionarySetValue(CFMutableDictionaryRef dict, CFStringRef key, CFTypeRef val);
void CFRelease(CFTypeRef object);
CFTypeRef CFRetain(CFTypeRef object);

#define CFSTR(text) bb_mock_intern(text)
#define kCFBooleanTrue ((CFTypeRef)&bb_mock_bool_true)
#define kCFBooleanFalse ((CFTypeRef)&bb_mock_bool_false)
#define kCFTypeDictionaryKeyCallBacks bb_mock_key_callbacks
#define kCFTypeDictionaryValueCallBacks bb_mock_val_callbacks
#endif

#ifndef ANNIBALE_BB_LAND_MASK
#define ANNIBALE_BB_LAND_MASK 0
#endif
#define BB_FRAMED_INSNS 13u
#define BB_CAP_MAX_SPAN 0x10000u   /* guard byte and cached value sit in one __DATA_DIRTY region */
#define BB_IPT_CALL_QUEUE_INSNS 8u
#define BB_IPT_GET_QUEUE_INSNS 10u
#define BB_IPT_SEND_STATUS_INSNS 14u
#define BB_IPT_INSTANCE_INSNS 9u
#define BB_IPT_MAX_SLOT_SPAN 0x1000u

#define BB_IPT_MGR_BAMBI_OFF 0xE8u
#define BB_BAMBI_RTPMGR_OFF 0xD8u
#define BB_RTPMGR_CTRL_MAP_OFF 0xB8u
#define BB_CTRL_TYPE_OFF 0x40u
#define BB_RTP_TYPE_AP 1u
#define BB_RTP_TYPE_BASEBAND 2u
#define BB_RTPMGR_MAX_CTRLS 8u
#define BB_RBTREE_MAX_DEPTH 16u

struct bb_scalar_cache {
	uint64_t guard_addr;
	uint64_t value_addr;
	uint8_t value_width; /* 1, 4 or 8, from the load opcode */
};

typedef struct bb_shared_cntrl {
	void *vtable;
	int64_t shared_owners;
	int64_t shared_weak_owners;
} bb_shared_cntrl_t;

typedef struct bb_ctrl_node {
	struct bb_ctrl_node *left;
	struct bb_ctrl_node *right;
	struct bb_ctrl_node *parent;
	uint8_t is_black;
	uint8_t pad0[7];
	uint32_t key;
	uint32_t pad1;
	void *ctrl_ptr;
	bb_shared_cntrl_t *ctrl_cntrl;
} bb_ctrl_node_t;

typedef struct bb_ctrl_map {
	bb_ctrl_node_t *begin_node;
	bb_ctrl_node_t *root;
	size_t size;
} bb_ctrl_map_t;

_Static_assert(offsetof(bb_shared_cntrl_t, shared_owners) == 0x08u, "shared_owners offset");
_Static_assert(offsetof(bb_ctrl_node_t, key) == 0x20u, "node.key offset");
_Static_assert(offsetof(bb_ctrl_node_t, ctrl_ptr) == 0x28u, "node.ctrl_ptr offset");
_Static_assert(offsetof(bb_ctrl_node_t, ctrl_cntrl) == 0x30u, "node.ctrl_cntrl offset");
_Static_assert(offsetof(bb_ctrl_map_t, root) == 0x08u, "map.root offset");
_Static_assert(offsetof(bb_ctrl_map_t, size) == 0x10u, "map.size offset");

typedef enum {
	BB_ALIAS_NOT_READY = 0,
	BB_ALIAS_APPLIED = 1,
	BB_ALIAS_ALREADY_DONE = 2,
	BB_ALIAS_INVALID_LAYOUT = 3,
} bb_alias_status_t;

typedef struct {
	bb_alias_status_t status;
	void *ap_ctrl;
	void *prev_bb_ctrl;
	bool released_prev;
} bb_alias_result_t;

/* every line goes to the kernel serial log, which survives a load-time exit; hook callers keep counts small */
unsigned long bb_host_log_count;

void
bb_say(const char *format, ...)
{
#ifdef ANNIBALE_BB_HOST_TEST
	(void)format; __atomic_add_fetch(&bb_host_log_count, 1, __ATOMIC_RELAXED);
#else
	char line[512];
	va_list args;
	int n;
	va_start(args, format);
	n = vsnprintf(line, sizeof(line), format, args);
	va_end(args);
	if (n <= 0)
		return;
	(void)sysctlbyname("kern.annibale.say", NULL, NULL, line, (size_t)(n < (int)sizeof(line) ? n : (int)sizeof(line) - 1) + 1);
#endif
}
/* interpose entry lines are capped per hook so a hot call path cannot flood the serial log */
static bool bb_entry_gate(int *counter)
{
	return __atomic_add_fetch(counter, 1, __ATOMIC_RELAXED) <= 16;
}

static bool
bb_decode_adrp_reg(uint64_t pc, uint32_t insn, uint32_t expected_rd, uint64_t *out_page)
{
	if (out_page == NULL || expected_rd > 30u || pc == 0u || (pc & 3u) != 0u) {
		return false;
	}
	if ((insn & 0x9F00001Fu) != (0x90000000u | expected_rd)) {
		return false;
	}
	uint32_t immlo = (insn >> 29) & 0x3u;
	uint32_t immhi = (insn >> 5) & 0x7FFFFu;
	uint32_t imm21 = (immhi << 2) | immlo;
	int64_t simm = (imm21 & (1u << 20)) != 0u ? (int64_t)((uint64_t)imm21 | ~0x1FFFFFuLL) : (int64_t)imm21;
	uint64_t base_page = pc & ~0xFFFuLL;
	if (simm < 0) {
		uint64_t mag = (uint64_t)(-simm) * 4096uLL;
		if (mag > base_page) {
			return false;
		}
		*out_page = base_page - mag;
	} else {
		uint64_t mag = (uint64_t)simm * 4096uLL;
		if (mag > UINT64_MAX - base_page) {
			return false;
		}
		*out_page = base_page + mag;
	}
	return true;
}

static bool
bb_decode_bl_target(uint64_t pc, uint32_t insn, uint64_t *out_target)
{
	if (out_target == NULL || pc == 0u || (pc & 3u) != 0u) {
		return false;
	}
	if ((insn & 0xFC000000u) != 0x94000000u) {
		return false;
	}
	uint32_t imm26 = insn & 0x03FFFFFFu;
	int64_t simm = (imm26 & (1u << 25)) != 0u ? (int64_t)((uint64_t)imm26 | ~0x03FFFFFFuLL) : (int64_t)imm26;
	uint64_t target;
	if (simm < 0) {
		uint64_t mag = (uint64_t)(-simm) * 4uLL;
		if (mag > pc) {
			return false;
		}
		target = pc - mag;
	} else {
		uint64_t mag = (uint64_t)simm * 4uLL;
		if (mag > UINT64_MAX - pc) {
			return false;
		}
		target = pc + mag;
	}
	if (target == 0u || (target & 3u) != 0u) {
		return false;
	}
	*out_target = target;
	return true;
}

/*
 * The framed cached-scalar prologue shared by the two capability functions:
 * pacibsp; stp x20,x19; stp x29,x30; add x29,sp; adrp+add x8 guard; ldaprb w8,[x8];
 * tbz w8,#0,init; adrp x8 page; ldr{,b,w} w0/x0,[x8,#imm] cached value; epilogue; retab.
 */
__attribute__((used)) static bool
bb_decode_framed_scalar(uint64_t fn_pc, const uint32_t insns[BB_FRAMED_INSNS], struct bb_scalar_cache *out)
{
	uint64_t guard_page = 0, val_page = 0, guard_addr, val_addr, span;
	uint32_t val_off;
	uint8_t width;
	if (fn_pc == 0u || (fn_pc & 3u) != 0u || fn_pc > UINT64_MAX - (BB_FRAMED_INSNS * 4uLL) || insns == NULL || out == NULL) {
		return false;
	}
	if (insns[0] != 0xD503237Fu || insns[1] != 0xA9BE4FF4u || insns[2] != 0xA9017BFDu || insns[3] != 0x910043FDu) {
		return false;
	}
	if (!bb_decode_adrp_reg(fn_pc + 16u, insns[4], 8u, &guard_page)) {
		return false;
	}
	if ((insns[5] & 0xFFC003FFu) != 0x91000108u) {
		return false;
	}
	uint32_t guard_off = (insns[5] >> 10) & 0xFFFu;
	if (insns[6] != 0x38BFC108u) {
		return false;
	}
	if ((insns[7] & 0xFFF8001Fu) != 0x36000008u) {
		return false;
	}
	uint32_t tbz_imm14 = (insns[7] >> 5) & 0x3FFFu;
	if (tbz_imm14 == 0u || (tbz_imm14 & 0x2000u) != 0u) {
		return false;
	}
	if (!bb_decode_adrp_reg(fn_pc + 32u, insns[8], 8u, &val_page)) {
		return false;
	}
	if ((insns[9] & 0xFFC003FFu) == 0x39400100u) {
		val_off = (insns[9] >> 10) & 0xFFFu;
		width = 1u;
	} else if ((insns[9] & 0xFFC003FFu) == 0xB9400100u) {
		val_off = ((insns[9] >> 10) & 0xFFFu) * 4u;
		width = 4u;
	} else if ((insns[9] & 0xFFC003FFu) == 0xF9400100u) {
		val_off = ((insns[9] >> 10) & 0xFFFu) * 8u;
		width = 8u;
	} else {
		return false;
	}
	if (insns[10] != 0xA9417BFDu || insns[11] != 0xA8C24FF4u || insns[12] != 0xD65F0FFFu) {
		return false;
	}
	if (guard_off > UINT64_MAX - guard_page || val_off > UINT64_MAX - val_page) {
		return false;
	}
	guard_addr = guard_page + guard_off;
	val_addr = val_page + val_off;
	if (guard_addr == 0u || val_addr == 0u || guard_addr == val_addr) {
		return false;
	}
	if ((val_addr & (uint64_t)(width - 1u)) != 0u) {
		return false;
	}
	span = guard_addr > val_addr ? (guard_addr - val_addr) : (val_addr - guard_addr);
	if (span > BB_CAP_MAX_SPAN) {
		return false;
	}
	out->guard_addr = guard_addr;
	out->value_addr = val_addr;
	out->value_width = width;
	return true;
}

/* Memory operations behind the delayed scalar landing. Production binds the vm_* primitives;
 * the host test binds checked copies against a local arena and programs failures. */
struct bb_mem_ops {
	bb_kern_return_t (*read_overwrite)(bb_address_t addr, void *buf, bb_size_t size, bb_size_t *copied);
	bb_kern_return_t (*write)(bb_address_t addr, const void *buf, bb_size_t size);
	bb_kern_return_t (*protect)(bb_address_t addr, bb_size_t size, bb_prot_t prot);
};

static bool bb_claim_landing(int *claimed)
{
	return __atomic_exchange_n(claimed, 1, __ATOMIC_ACQ_REL) == 0;
}

/* BB_LAND_MASK bit0 lands getPacketFilteringVersion, bit1 lands supportedPDPContextCount */
static bool bb_land_wanted(int mask, bool is_pdp)
{
	return is_pdp ? (mask & 2) != 0 : (mask & 1) != 0;
}

/*
 * Land one scalar override at runtime: decode the framed prologue, call the original once
 * through the normal path (its own initialization completes), then write only the cached value
 * slot through the ops primitives and verify by reading back. The guard byte is never written.
 */
static bool
bb_land_scalar(const struct bb_mem_ops *ops, bb_size_t page_size, uint64_t fn_pc, void *sym, const char *label, uint8_t width, uint64_t desired, bool direct_write)
{
	uint64_t want = width == 1u ? (desired != 0uLL ? 1uLL : 0uLL) : width == 4u ? (desired & 0xFFFFFFFFuLL) : desired;
	uint32_t insns[BB_FRAMED_INSNS];
	struct bb_scalar_cache cache;
	bb_size_t copied = 0;
	bb_kern_return_t kr;
	if (ops == NULL || ops->read_overwrite == NULL || ops->write == NULL || ops->protect == NULL || sym == NULL ||
	    page_size == 0u || (page_size & (page_size - 1u)) != 0u) {
		bb_say("annibale: bb: %s landing bad arguments (skipped)\n", label);
		return false;
	}
	kr = ops->read_overwrite((bb_address_t)fn_pc, insns, sizeof(insns), &copied);
	if (kr != KERN_SUCCESS || copied != sizeof(insns)) {
		bb_say("annibale: bb: %s insn read failed kr=%d copied=%llu (skipped)\n", label, (int)kr, (unsigned long long)copied);
		return false;
	}
	if (!bb_decode_framed_scalar(fn_pc, insns, &cache) || cache.value_width != width) {
		bb_say("annibale: bb: %s prologue mismatch at 0x%llx (skipped)\n", label, (unsigned long long)fn_pc);
		return false;
	}
	bb_say("annibale: bb: %s landing pc=0x%llx guard=0x%llx value=0x%llx width=%u\n", label, (unsigned long long)fn_pc, (unsigned long long)cache.guard_addr, (unsigned long long)cache.value_addr, (unsigned)cache.value_width);
	if (direct_write) {
		bb_say("annibale: bb: %s landing direct-write path (original not called)\n", label);
	} else {
		bb_say("annibale: bb: %s calling original\n", label);
		uint64_t orig = 0;
		if (width == 4u)
			orig = ((uint32_t (*)(void))sym)();
		else if (width == 1u)
			orig = ((uint8_t (*)(void))sym)();
		else
			orig = ((uint64_t (*)(void))sym)();
		bb_say("annibale: bb: %s original returned %llu\n", label, (unsigned long long)orig);
	}
	uint8_t guard = 0;
	uint64_t current = 0;
	kr = ops->read_overwrite((bb_address_t)cache.guard_addr, &guard, 1u, &copied);
	if (kr != KERN_SUCCESS || copied != 1u) {
		bb_say("annibale: bb: %s guard read failed kr=%d (skipped)\n", label, (int)kr);
		return false;
	}
	kr = ops->read_overwrite((bb_address_t)cache.value_addr, &current, width, &copied);
	if (kr != KERN_SUCCESS || copied != width) {
		bb_say("annibale: bb: %s value read failed kr=%d (skipped)\n", label, (int)kr);
		return false;
	}
	bb_say("annibale: bb: %s pre-write guard=%u current=%llu want=%llu\n", label, (unsigned)guard, (unsigned long long)current, (unsigned long long)want);
	bb_address_t pages[2];
	int npages = 0;
	pages[npages++] = (bb_address_t)(cache.value_addr & ~((uint64_t)page_size - 1u));
	if (direct_write) {
		bb_address_t guard_page = (bb_address_t)(cache.guard_addr & ~((uint64_t)page_size - 1u));
		if (guard_page != pages[0])
			pages[npages++] = guard_page;
	}
	int protected_count = 0;
	for (int i = 0; i < npages; i++) {
		kr = ops->protect(pages[i], page_size, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
		bb_say("annibale: bb: %s protect page=0x%llx kr=%d\n", label, (unsigned long long)pages[i], (int)kr);
		if (kr != KERN_SUCCESS) {
			for (int j = 0; j < protected_count; j++) {
				bb_kern_return_t rkr = ops->protect(pages[j], page_size, VM_PROT_READ);
				bb_say("annibale: bb: %s restore page=0x%llx kr=%d\n", label, (unsigned long long)pages[j], (int)rkr);
			}
			bb_say("annibale: bb: %s protect failed, write skipped\n", label);
			return false;
		}
		protected_count++;
	}
	kr = ops->write((bb_address_t)cache.value_addr, &want, width);
	bb_say("annibale: bb: %s value write addr=0x%llx width=%u kr=%d\n", label, (unsigned long long)cache.value_addr, (unsigned)width, (int)kr);
	if (kr == KERN_SUCCESS && direct_write) {
		uint8_t g = (uint8_t)(guard | 1u);
		kr = ops->write((bb_address_t)cache.guard_addr, &g, 1u);
		bb_say("annibale: bb: %s guard write addr=0x%llx kr=%d\n", label, (unsigned long long)cache.guard_addr, (int)kr);
	}
	for (int i = 0; i < protected_count; i++) {
		bb_kern_return_t rkr = ops->protect(pages[i], page_size, VM_PROT_READ);
		bb_say("annibale: bb: %s restore page=0x%llx kr=%d\n", label, (unsigned long long)pages[i], (int)rkr);
	}
	if (kr != KERN_SUCCESS) {
		bb_say("annibale: bb: %s write failed kr=%d (skipped)\n", label, (int)kr);
		return false;
	}
	uint8_t rb_guard = 0;
	uint64_t rb_value = 0;
	bb_kern_return_t krg = ops->read_overwrite((bb_address_t)cache.guard_addr, &rb_guard, 1u, &copied);
	bb_kern_return_t krv = ops->read_overwrite((bb_address_t)cache.value_addr, &rb_value, width, &copied);
	bb_say("annibale: bb: %s readback guard=%u value=%llu (kr=%d/%d)\n", label, (unsigned)rb_guard, (unsigned long long)rb_value, (int)krg, (int)krv);
	return krg == KERN_SUCCESS && krv == KERN_SUCCESS && rb_value == want && (rb_guard & 1u) != 0u;
}

/* IMSClientManager::callOnImsQueue prologue: exact 7 words, then bl ims::getQueue */
static bool
bb_decode_call_queue_bl(uint64_t fn_pc, const uint32_t insns[BB_IPT_CALL_QUEUE_INSNS], uint64_t *out_target)
{
	if (fn_pc == 0u || (fn_pc & 3u) != 0u || fn_pc > UINT64_MAX - (BB_IPT_CALL_QUEUE_INSNS * 4uLL) || insns == NULL || out_target == NULL) {
		return false;
	}
	if (insns[0] != 0xD503237Fu || insns[1] != 0xD100C3FFu || insns[2] != 0xA9014FF4u || insns[3] != 0xA9027BFDu || insns[4] != 0x910083FDu || insns[5] != 0xAA0003F4u || insns[6] != 0x910023E8u) {
		return false;
	}
	return bb_decode_bl_target(fn_pc + 7u * 4u, insns[7], out_target);
}

/* ims::getQueue prologue: exact 6 words, adrp x21, ldr x20 slot, cbz guard, str x20,[x19] */
static bool
bb_decode_get_queue_slot(uint64_t fn_pc, const uint32_t insns[BB_IPT_GET_QUEUE_INSNS], uint64_t *out_slot)
{
	uint64_t page = 0;
	if (fn_pc == 0u || (fn_pc & 3u) != 0u || fn_pc > UINT64_MAX - (BB_IPT_GET_QUEUE_INSNS * 4uLL) || insns == NULL || out_slot == NULL) {
		return false;
	}
	if (insns[0] != 0xD503237Fu || insns[1] != 0xA9BD57F6u || insns[2] != 0xA9014FF4u || insns[3] != 0xA9027BFDu || insns[4] != 0x910083FDu || insns[5] != 0xAA0803F3u) {
		return false;
	}
	if (!bb_decode_adrp_reg(fn_pc + 6u * 4u, insns[6], 21u, &page)) {
		return false;
	}
	if ((insns[7] & 0xFFC003FFu) != 0xF94002B4u) {
		return false;
	}
	if ((insns[8] & 0xFF00001Fu) != 0xB4000014u) {
		return false;
	}
	uint32_t cbz_imm19 = (insns[8] >> 5) & 0x7FFFFu;
	if (cbz_imm19 == 0u || (cbz_imm19 & 0x40000u) != 0u) {
		return false;
	}
	if (insns[9] != 0xF9000274u) {
		return false;
	}
	uint64_t slot_off = (uint64_t)(((insns[7] >> 10) & 0xFFFu) * 8u);
	if (slot_off > UINT64_MAX - page) {
		return false;
	}
	uint64_t slot = page + slot_off;
	if (slot == 0u || (slot & 7u) != 0u) {
		return false;
	}
	*out_slot = slot;
	return true;
}

/* IMSCallManager::sendCallStatusRequest prologue: exact words, bl at [12] to instance() */
static bool
bb_decode_send_status_bl(uint64_t fn_pc, const uint32_t insns[BB_IPT_SEND_STATUS_INSNS], uint64_t *out_target)
{
	if (fn_pc == 0u || (fn_pc & 3u) != 0u || fn_pc > UINT64_MAX - (BB_IPT_SEND_STATUS_INSNS * 4uLL) || insns == NULL || out_target == NULL) {
		return false;
	}
	if (insns[0] != 0xD503237Fu || insns[1] != 0xD10283FFu || insns[2] != 0xA90757F6u || insns[3] != 0xA9084FF4u ||
	    insns[4] != 0xA9097BFDu || insns[5] != 0x910243FDu || insns[6] != 0xAA0403F5u || insns[7] != 0xAA0303F6u ||
	    insns[8] != 0xAA0203F3u || insns[9] != 0xAA0103F4u || insns[10] != 0xB81D83A2u || insns[11] != 0xD10103A8u || insns[13] != 0xF85C03A0u) {
		return false;
	}
	return bb_decode_bl_target(fn_pc + 12u * 4u, insns[12], out_target);
}

/* IPTelephonyManager::instance prologue: exact 6 words, adrp x20, ldr x8 slot, cbnz guard */
static bool
bb_decode_instance_slot(uint64_t fn_pc, const uint32_t insns[BB_IPT_INSTANCE_INSNS], uint64_t *out_slot)
{
	uint64_t page = 0;
	if (fn_pc == 0u || (fn_pc & 3u) != 0u || fn_pc > UINT64_MAX - (BB_IPT_INSTANCE_INSNS * 4uLL) || insns == NULL || out_slot == NULL) {
		return false;
	}
	if (insns[0] != 0xD503237Fu || insns[1] != 0xD10103FFu || insns[2] != 0xA9024FF4u || insns[3] != 0xA9037BFDu || insns[4] != 0x9100C3FDu || insns[5] != 0xAA0803F3u) {
		return false;
	}
	if (!bb_decode_adrp_reg(fn_pc + 6u * 4u, insns[6], 20u, &page)) {
		return false;
	}
	if ((insns[7] & 0xFFC003FFu) != 0xF9400288u) {
		return false;
	}
	if ((insns[8] & 0xFF00001Fu) != 0xB5000008u) {
		return false;
	}
	uint32_t cbnz_imm19 = (insns[8] >> 5) & 0x7FFFFu;
	if (cbnz_imm19 == 0u || (cbnz_imm19 & 0x40000u) != 0u) {
		return false;
	}
	uint64_t slot_off = (uint64_t)(((insns[7] >> 10) & 0xFFFu) * 8u);
	if (slot_off > UINT64_MAX - page) {
		return false;
	}
	uint64_t slot = page + slot_off;
	if (slot == 0u || (slot & 7u) != 0u) {
		return false;
	}
	*out_slot = slot;
	return true;
}

static bool
bb_validate_slot_pair(uint64_t mgr_slot, uint64_t queue_slot)
{
	if (mgr_slot == 0u || queue_slot == 0u || (mgr_slot & 7u) != 0u || (queue_slot & 7u) != 0u) {
		return false;
	}
	return queue_slot > mgr_slot && (queue_slot - mgr_slot) <= BB_IPT_MAX_SLOT_SPAN;
}

static bb_ctrl_node_t *
bb_ctrl_find(const bb_ctrl_map_t *map, uint32_t key, bool *out_corrupt)
{
	if (out_corrupt != NULL) {
		*out_corrupt = false;
	}
	if (map == NULL || map->root == NULL) {
		return NULL;
	}
	bb_ctrl_node_t *cur = map->root;
	for (uint32_t depth = 0u; depth < BB_RBTREE_MAX_DEPTH && cur != NULL; depth++) {
		if (((uintptr_t)cur & 7u) != 0u) {
			if (out_corrupt != NULL) {
				*out_corrupt = true;
			}
			return NULL;
		}
		if (cur->key == key) {
			return cur;
		}
		cur = (key < cur->key) ? cur->left : cur->right;
	}
	if (cur != NULL && out_corrupt != NULL) {
		*out_corrupt = true;
	}
	return NULL;
}

/*
 * Point m_controllers[Baseband] at the AP controller object. Runs only on the ims queue.
 * Retains the AP shared_ptr before overwriting the Baseband slot, then releases the previous
 * Baseband controller through the caller-supplied release function (libc++ __release_shared).
 */
static bb_alias_status_t
bb_alias_rtp(bb_ctrl_map_t *map, void (*release_fn)(void *), bb_alias_result_t *out)
{
	if (out != NULL) {
		memset(out, 0, sizeof(*out));
		out->status = BB_ALIAS_NOT_READY;
	}
	if (map == NULL) {
		return BB_ALIAS_NOT_READY;
	}
	if (map->size > BB_RTPMGR_MAX_CTRLS) {
		if (out != NULL) {
			out->status = BB_ALIAS_INVALID_LAYOUT;
		}
		return BB_ALIAS_INVALID_LAYOUT;
	}
	if (map->root == NULL || map->size < 2u) {
		return BB_ALIAS_NOT_READY;
	}
	bool corrupt_ap = false, corrupt_bb = false;
	bb_ctrl_node_t *node_ap = bb_ctrl_find(map, BB_RTP_TYPE_AP, &corrupt_ap);
	bb_ctrl_node_t *node_bb = bb_ctrl_find(map, BB_RTP_TYPE_BASEBAND, &corrupt_bb);
	if (corrupt_ap || corrupt_bb) {
		if (out != NULL) {
			out->status = BB_ALIAS_INVALID_LAYOUT;
		}
		return BB_ALIAS_INVALID_LAYOUT;
	}
	if (node_ap == NULL || node_bb == NULL) {
		return BB_ALIAS_NOT_READY;
	}
	void *ap_ptr = node_ap->ctrl_ptr;
	bb_shared_cntrl_t *ap_cntrl = node_ap->ctrl_cntrl;
	void *bb_ptr = node_bb->ctrl_ptr;
	bb_shared_cntrl_t *bb_cntrl = node_bb->ctrl_cntrl;
	if (ap_ptr == NULL || ap_cntrl == NULL || bb_ptr == NULL || bb_cntrl == NULL ||
	    ((uintptr_t)ap_ptr & 7u) != 0u || ((uintptr_t)ap_cntrl & 7u) != 0u ||
	    ((uintptr_t)bb_ptr & 7u) != 0u || ((uintptr_t)bb_cntrl & 7u) != 0u) {
		if (out != NULL) {
			out->status = BB_ALIAS_INVALID_LAYOUT;
		}
		return BB_ALIAS_INVALID_LAYOUT;
	}
	uint32_t ap_type = *(const uint32_t *)((const uint8_t *)ap_ptr + BB_CTRL_TYPE_OFF);
	uint32_t bb_type = *(const uint32_t *)((const uint8_t *)bb_ptr + BB_CTRL_TYPE_OFF);
	if (ap_type != BB_RTP_TYPE_AP) {
		if (out != NULL) {
			out->status = BB_ALIAS_INVALID_LAYOUT;
		}
		return BB_ALIAS_INVALID_LAYOUT;
	}
	if (bb_ptr == ap_ptr && bb_cntrl == ap_cntrl) {
		if (out != NULL) {
			out->status = BB_ALIAS_ALREADY_DONE;
			out->ap_ctrl = ap_ptr;
			out->prev_bb_ctrl = bb_ptr;
		}
		return BB_ALIAS_ALREADY_DONE;
	}
	if (bb_type != BB_RTP_TYPE_BASEBAND) {
		if (out != NULL) {
			out->status = BB_ALIAS_INVALID_LAYOUT;
		}
		return BB_ALIAS_INVALID_LAYOUT;
	}
	/* libc++ shared_owners is 0-based: 0 means one strong owner, negative means expired */
	int64_t ap_owners = __atomic_load_n(&ap_cntrl->shared_owners, __ATOMIC_ACQUIRE);
	int64_t bb_owners = __atomic_load_n(&bb_cntrl->shared_owners, __ATOMIC_ACQUIRE);
	if (ap_owners < 0 || ap_owners == INT64_MAX || bb_owners < 0) {
		if (out != NULL) {
			out->status = BB_ALIAS_INVALID_LAYOUT;
		}
		return BB_ALIAS_INVALID_LAYOUT;
	}
	(void)__atomic_fetch_add(&ap_cntrl->shared_owners, 1, __ATOMIC_RELAXED);
	node_bb->ctrl_ptr = ap_ptr;
	node_bb->ctrl_cntrl = ap_cntrl;
	bool released = false;
	if (release_fn != NULL) {
		release_fn(bb_cntrl);
		released = true;
	}
	if (out != NULL) {
		out->status = BB_ALIAS_APPLIED;
		out->ap_ctrl = ap_ptr;
		out->prev_bb_ctrl = bb_ptr;
		out->released_prev = released;
	}
	return BB_ALIAS_APPLIED;
}

static bool
bb_should_use_ap_decide(bool active, bool is_wifi, bool is_ap_only, bool is_cs,
    bool (*orig_fn)(bool, bool, bool))
{
	(void)is_wifi;
	(void)is_ap_only;
	if (active) {
		return is_cs ? false : true;
	}
	return orig_fn != NULL ? orig_fn(is_wifi, is_ap_only, is_cs) : false;
}

/* ------------------------------------------------------------------ */
/* IMSConfig dictionary patch (shared by the three plist entry points) */

static int bb_active;
#ifndef ANNIBALE_BB_HOST_TEST
static void bb_maybe_nudge_rtp(bool kick_burst);
#endif
static uint32_t bb_patch_count;
static int bb_patch_entry_count;
static _Thread_local uint32_t bb_verify_depth;

void
bb_verify_enter(void)
{
	if (bb_verify_depth < UINT32_MAX) {
		bb_verify_depth++;
	}
}

void
bb_verify_leave(void)
{
	if (bb_verify_depth > 0u) {
		bb_verify_depth--;
	}
}

static bool
bb_ims_ap_already_patched(CFDictionaryRef ims)
{
	CFTypeRef media = CFDictionaryGetValue(ims, CFSTR("Media"));
	if (media == NULL || CFGetTypeID(media) != CFDictionaryGetTypeID()) {
		return false;
	}
	CFTypeRef voap = CFDictionaryGetValue((CFDictionaryRef)media, CFSTR("VoiceOnAP"));
	if (voap == NULL || CFGetTypeID(voap) != CFDictionaryGetTypeID()) {
		return false;
	}
	if (CFDictionaryGetValue((CFDictionaryRef)voap, CFSTR("EnableAPOnlyMode")) != kCFBooleanTrue) {
		return false;
	}
	CFTypeRef internal = CFDictionaryGetValue(ims, CFSTR("Internal"));
	if (internal == NULL || CFGetTypeID(internal) != CFDictionaryGetTypeID()) {
		return false;
	}
	return CFDictionaryGetValue((CFDictionaryRef)internal, CFSTR("UseAPMediaStack")) == kCFBooleanTrue && CFDictionaryGetValue((CFDictionaryRef)internal, CFSTR("AllowRTPStackHandover")) == kCFBooleanFalse;
}

static CFMutableDictionaryRef
bb_clone_or_create(CFDictionaryRef parent, CFStringRef key)
{
	CFTypeRef existing = CFDictionaryGetValue(parent, key);
	if (existing != NULL && CFGetTypeID(existing) == CFDictionaryGetTypeID()) {
		return CFDictionaryCreateMutableCopy(NULL, 0, (CFDictionaryRef)existing);
	}
	return CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
}

CFTypeRef
bb_patch_ims_config_plist(CFTypeRef plist, const char *src)
{
	if (bb_entry_gate(&bb_patch_entry_count))
		bb_say("annibale: bb: ims patch entry plist=%p src=%p\n", (const void *)plist, (const void *)src);
	if (plist == NULL || __atomic_load_n(&bb_active, __ATOMIC_ACQUIRE) == 0) {
		return plist;
	}
	if (bb_verify_depth > 0u) {
		return plist;
	}
	if (CFGetTypeID(plist) != CFDictionaryGetTypeID()) {
		return plist;
	}
	CFDictionaryRef root = (CFDictionaryRef)plist;
	CFTypeRef orig_ims = CFDictionaryGetValue(root, CFSTR("IMSConfig"));
	if (orig_ims == NULL || CFGetTypeID(orig_ims) != CFDictionaryGetTypeID()) {
		return plist;
	}
	if (bb_ims_ap_already_patched((CFDictionaryRef)orig_ims)) {
		return plist;
	}
	CFMutableDictionaryRef root_mut = CFDictionaryCreateMutableCopy(NULL, 0, root);
	CFMutableDictionaryRef ims_mut = root_mut != NULL ? CFDictionaryCreateMutableCopy(NULL, 0, (CFDictionaryRef)orig_ims) : NULL;
	if (root_mut == NULL || ims_mut == NULL) {
		if (root_mut != NULL) {
			CFRelease(root_mut);
		}
		return plist;
	}
	CFMutableDictionaryRef media_mut = bb_clone_or_create(ims_mut, CFSTR("Media"));
	CFMutableDictionaryRef voap_mut = media_mut != NULL ? bb_clone_or_create(media_mut, CFSTR("VoiceOnAP")) : NULL;
	CFMutableDictionaryRef int_mut = bb_clone_or_create(ims_mut, CFSTR("Internal"));
	if (media_mut == NULL || voap_mut == NULL || int_mut == NULL) {
		if (int_mut != NULL) {
			CFRelease(int_mut);
		}
		if (voap_mut != NULL) {
			CFRelease(voap_mut);
		}
		if (media_mut != NULL) {
			CFRelease(media_mut);
		}
		CFRelease(ims_mut);
		CFRelease(root_mut);
		return plist;
	}
	CFDictionarySetValue(voap_mut, CFSTR("EnableAPOnlyMode"), kCFBooleanTrue);
	CFDictionarySetValue(media_mut, CFSTR("VoiceOnAP"), voap_mut);
	CFRelease(voap_mut);
	CFDictionarySetValue(ims_mut, CFSTR("Media"), media_mut);
	CFRelease(media_mut);
	CFDictionarySetValue(int_mut, CFSTR("UseAPMediaStack"), kCFBooleanTrue);
	CFDictionarySetValue(int_mut, CFSTR("AllowRTPStackHandover"), kCFBooleanFalse);
	CFDictionarySetValue(ims_mut, CFSTR("Internal"), int_mut);
	CFRelease(int_mut);
	CFDictionarySetValue(root_mut, CFSTR("IMSConfig"), ims_mut);
	CFRelease(ims_mut);
	CFRelease(plist);
	uint32_t cnt = __atomic_add_fetch(&bb_patch_count, 1u, __ATOMIC_RELAXED);
	if (cnt <= 4u) {
		bb_say("annibale: bb: patched IMSConfig (src=%s count=%u)\n",
		    src != NULL ? src : "?", (unsigned)cnt);
	}
#ifndef ANNIBALE_BB_HOST_TEST
	bb_maybe_nudge_rtp(true);
#endif
	return root_mut;
}

#ifndef ANNIBALE_BB_HOST_TEST

/* ------------------------------------------------------------------ */
/* Runtime: capability overrides, interposes, RTP alias dispatch       */

static bool bb_read_exact(vm_address_t addr, void *buf, vm_size_t size)
{
	vm_size_t copied = 0;
	return vm_read_overwrite(mach_task_self(), addr, size, (vm_offset_t)(uintptr_t)buf, &copied) == KERN_SUCCESS && copied == size;
}

static bb_kern_return_t bb_real_read(bb_address_t addr, void *buf, bb_size_t size, bb_size_t *copied)
{
	return vm_read_overwrite(mach_task_self(), addr, size, (vm_offset_t)(uintptr_t)buf, copied);
}

static bb_kern_return_t bb_real_write(bb_address_t addr, const void *buf, bb_size_t size)
{
	return vm_write(mach_task_self(), addr, (vm_offset_t)(uintptr_t)buf, size);
}

static bb_kern_return_t bb_real_protect(bb_address_t addr, bb_size_t size, bb_prot_t prot)
{
	return vm_protect(mach_task_self(), addr, size, FALSE, prot);
}

static const struct bb_mem_ops bb_real_ops = { bb_real_read, bb_real_write, bb_real_protect };

static int bb_scalar_armed;
static int bb_scalar_landing_claimed;

__attribute__((used)) static void
bb_land_one(const char *sym_name, const char *label, uint8_t width, uint64_t desired, bool direct_write)
{
	bb_say("annibale: bb: %s landing begin sym=%s\n", label, sym_name);
	void *sym = dlsym(RTLD_DEFAULT, sym_name);
	if (sym == NULL) { bb_say("annibale: bb: %s dlsym returned NULL (landing failed)\n", label); return; }
	uintptr_t pc = (uintptr_t)ptrauth_strip(sym, ptrauth_key_function_pointer);
	bb_say("annibale: bb: %s dlsym=%p pc=0x%lx\n", label, sym, (unsigned long)pc);
	if (!bb_land_scalar(&bb_real_ops, (bb_size_t)vm_page_size, (uint64_t)pc, sym, label, width, desired, direct_write))
		bb_say("annibale: bb: %s landing failed (see lines above)\n", label);
}

void
bb_try_land_scalars(void)
{
	if (__atomic_load_n(&bb_scalar_armed, __ATOMIC_ACQUIRE) == 0 || !bb_claim_landing(&bb_scalar_landing_claimed))
		return;
	bb_say("annibale: bb: scalar landing triggered mask=%d pkt=%d pdp=%d\n", ANNIBALE_BB_LAND_MASK, bb_land_wanted(ANNIBALE_BB_LAND_MASK, false) ? 1 : 0, bb_land_wanted(ANNIBALE_BB_LAND_MASK, true) ? 1 : 0);
#if (ANNIBALE_BB_LAND_MASK & 1)
	bb_land_one("_ZN12capabilities5radio25getPacketFilteringVersionEv", "getPacketFilteringVersion", 4u, 0uLL, false);
#endif
#if (ANNIBALE_BB_LAND_MASK & 2)
	bb_land_one("_ZN12capabilities2ct24supportedPDPContextCountEv", "supportedPDPContextCount", 8u, 4uLL, true);
#endif
	bb_say("annibale: bb: scalar landing finished\n");
}

#ifndef ANNIBALE_BB_NO_INTERPOSE
#define DYLD_INTERPOSE(_replacement, _replacee) \
	__attribute__((used)) static const struct { \
		const void *replacement; \
		const void *replacee; \
	} _interpose_##_replacee __attribute__((section("__DATA,__interpose"))) = { \
		(const void *)(uintptr_t)&_replacement, \
		(const void *)(uintptr_t)&_replacee \
	};
#else
/* isolation build: hook bodies stay compiled (used attribute) but nothing registers in __interpose */
#define DYLD_INTERPOSE(_replacement, _replacee)
#endif

__attribute__((used)) static CFPropertyListRef
bb_CFPropertyListCreateWithData(CFAllocatorRef allocator, CFDataRef data, CFOptionFlags options,
    CFPropertyListFormat *format, CFErrorRef *error)
{
	static int entry_count;
	if (bb_entry_gate(&entry_count))
		bb_say("annibale: bb: CFPropertyListCreateWithData entry alloc=%p data=%p options=0x%lx\n", (const void *)allocator, (const void *)data, (unsigned long)options);
	bb_try_land_scalars();
	CFPropertyListRef plist = CFPropertyListCreateWithData(allocator, data, options, format, error);
	return bb_patch_ims_config_plist(plist, "CFPropertyListCreateWithData");
}
DYLD_INTERPOSE(bb_CFPropertyListCreateWithData, CFPropertyListCreateWithData)

__attribute__((used)) static CFPropertyListRef
bb_CFPropertyListCreateWithStream(CFAllocatorRef allocator, CFReadStreamRef stream, CFIndex streamLength,
    CFOptionFlags options, CFPropertyListFormat *format, CFErrorRef *error)
{
	static int entry_count;
	if (bb_entry_gate(&entry_count))
		bb_say("annibale: bb: CFPropertyListCreateWithStream entry alloc=%p stream=%p length=%ld\n", (const void *)allocator, (const void *)stream, (long)streamLength);
	bb_try_land_scalars();
	CFPropertyListRef plist = CFPropertyListCreateWithStream(allocator, stream, streamLength, options, format, error);
	return bb_patch_ims_config_plist(plist, "CFPropertyListCreateWithStream");
}
DYLD_INTERPOSE(bb_CFPropertyListCreateWithStream, CFPropertyListCreateWithStream)

extern bool orig_shouldUseAPMediaStack(bool is_wifi, bool is_ap_only, bool is_cs)
    __asm__("__ZN2sd28IMSSubscriberConfigInterface21shouldUseAPMediaStackEbbb");

static uint32_t bb_should_ap_count;
static int bb_should_ap_entry_count;

__attribute__((used)) static bool
bb_shouldUseAPMediaStack(bool is_wifi, bool is_ap_only, bool is_cs)
{
	if (bb_entry_gate(&bb_should_ap_entry_count))
		bb_say("annibale: bb: shouldUseAPMediaStack entry wifi=%d apOnly=%d cs=%d\n", (int)is_wifi, (int)is_ap_only, (int)is_cs);
	bb_try_land_scalars();
	bool active = __atomic_load_n(&bb_active, __ATOMIC_ACQUIRE) != 0;
	bool res = bb_should_use_ap_decide(active, is_wifi, is_ap_only, is_cs, orig_shouldUseAPMediaStack);
	if (active) {
		uint32_t cnt = __atomic_add_fetch(&bb_should_ap_count, 1u, __ATOMIC_RELAXED);
		if (cnt <= 4u) {
			bb_say("annibale: bb: shouldUseAPMediaStack(wifi=%d apOnly=%d cs=%d) -> %d (count=%u)\n",
			    (int)is_wifi, (int)is_ap_only, (int)is_cs, (int)res, (unsigned)cnt);
		}
		bb_maybe_nudge_rtp(true);
	}
	return res;
}
DYLD_INTERPOSE(bb_shouldUseAPMediaStack, orig_shouldUseAPMediaStack)


/* RTP alias dispatch: the check itself runs serialized on the ims queue */
static volatile uintptr_t *bb_queue_slot;
static volatile uintptr_t *bb_mgr_slot;
static void (*bb_release_shared)(void *);
static int bb_rtp_ready;
static int bb_rtp_done;
static int bb_rtp_queued;
static int bb_rtp_burst_active;

static void
bb_check_rtp_on_ims_queue(void *ctx)
{
	static int block_log_count;
	bool log_it = __atomic_add_fetch(&block_log_count, 1, __ATOMIC_RELAXED) <= 2;
	(void)ctx;
	__atomic_store_n(&bb_rtp_queued, 0, __ATOMIC_RELEASE);
	if (__atomic_load_n(&bb_rtp_ready, __ATOMIC_ACQUIRE) == 0 ||
	    __atomic_load_n(&bb_rtp_done, __ATOMIC_ACQUIRE) != 0 || bb_mgr_slot == NULL) {
		return;
	}
	uintptr_t mgr_raw = __atomic_load_n(bb_mgr_slot, __ATOMIC_ACQUIRE);
	uintptr_t queue_raw = bb_queue_slot != NULL ? __atomic_load_n(bb_queue_slot, __ATOMIC_ACQUIRE) : 0u;
	if (log_it)
		bb_say("annibale: bb: alias block queue=%p mgr=%p\n", (void *)queue_raw, (void *)mgr_raw);
	if (mgr_raw == 0u || (mgr_raw & 7u) != 0u) {
		return;
	}
	uintptr_t bambi_raw = *(const uintptr_t *)(const void *)(mgr_raw + BB_IPT_MGR_BAMBI_OFF);
	if (bambi_raw == 0u || (bambi_raw & 7u) != 0u) {
		return;
	}
	uintptr_t rtp_raw = *(const uintptr_t *)(const void *)(bambi_raw + BB_BAMBI_RTPMGR_OFF);
	if (rtp_raw == 0u || (rtp_raw & 7u) != 0u) {
		return;
	}
	bb_ctrl_map_t *ctrl_map = (bb_ctrl_map_t *)(void *)(rtp_raw + BB_RTPMGR_CTRL_MAP_OFF);
	bb_alias_result_t res;
	bb_alias_status_t st = bb_alias_rtp(ctrl_map, bb_release_shared, &res);
	if (st == BB_ALIAS_APPLIED || st == BB_ALIAS_ALREADY_DONE) {
		__atomic_store_n(&bb_rtp_done, 1, __ATOMIC_RELEASE);
		bb_say("annibale: bb: aliased RTPManager m_controllers[Baseband] -> AP (status=%u rtp=%p ap=%p prev=%p released=%u)\n",
		    (unsigned)st, (void *)rtp_raw, res.ap_ctrl, res.prev_bb_ctrl, res.released_prev ? 1u : 0u);
	} else if (st == BB_ALIAS_INVALID_LAYOUT) {
		__atomic_store_n(&bb_rtp_ready, 0, __ATOMIC_RELEASE);
		bb_say("annibale: bb: RTPManager layout mismatch at rtp=%p (fail-closed)\n", (void *)rtp_raw);
	}
}

static void
bb_enqueue_rtp_check(void)
{
	if (bb_queue_slot == NULL) {
		return;
	}
	uintptr_t q_raw = __atomic_load_n(bb_queue_slot, __ATOMIC_ACQUIRE);
	if (q_raw == 0u || (q_raw & 7u) != 0u) {
		return;
	}
	int expected = 0;
	if (!__atomic_compare_exchange_n(&bb_rtp_queued, &expected, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
		return;
	}
	bb_try_land_scalars();
	dispatch_async_f((dispatch_queue_t)(void *)q_raw, NULL, bb_check_rtp_on_ims_queue);
}

static const uint32_t bb_rtp_burst_delays_ms[] = { 50u, 100u, 150u, 250u, 500u, 1000u, 2000u, 3000u };

static void
bb_rtp_burst_step(void *ctx)
{
	size_t step = (size_t)(uintptr_t)ctx;
	size_t nsteps = sizeof(bb_rtp_burst_delays_ms) / sizeof(bb_rtp_burst_delays_ms[0]);
	if (__atomic_load_n(&bb_rtp_ready, __ATOMIC_ACQUIRE) == 0 ||
	    __atomic_load_n(&bb_rtp_done, __ATOMIC_ACQUIRE) != 0) {
		__atomic_store_n(&bb_rtp_burst_active, 0, __ATOMIC_RELEASE);
		return;
	}
	bb_enqueue_rtp_check();
	if (step < nsteps && __atomic_load_n(&bb_rtp_done, __ATOMIC_ACQUIRE) == 0) {
		int64_t delay_ns = (int64_t)bb_rtp_burst_delays_ms[step] * (int64_t)NSEC_PER_MSEC;
		dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, delay_ns),
		    dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), (void *)(uintptr_t)(step + 1u), bb_rtp_burst_step);
	} else {
		__atomic_store_n(&bb_rtp_burst_active, 0, __ATOMIC_RELEASE);
	}
}

static void
bb_maybe_nudge_rtp(bool kick_burst)
{
	if (__atomic_load_n(&bb_rtp_ready, __ATOMIC_ACQUIRE) == 0 ||
	    __atomic_load_n(&bb_rtp_done, __ATOMIC_ACQUIRE) != 0) {
		return;
	}
	bb_enqueue_rtp_check();
	if (kick_burst) {
		int expected = 0;
		if (__atomic_compare_exchange_n(&bb_rtp_burst_active, &expected, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
			int64_t delay_ns = (int64_t)bb_rtp_burst_delays_ms[0] * (int64_t)NSEC_PER_MSEC;
			dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, delay_ns),
			    dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), (void *)(uintptr_t)1u, bb_rtp_burst_step);
		}
	}
}

static void
bb_init_rtp_guard(void)
{
	bb_say("annibale: bb: rtp guard init begin\n");
	void *sym_callq = dlsym(RTLD_DEFAULT, "_ZN16IMSClientManager14callOnImsQueueEU13block_pointerFvvE");
	void *sym_sendst = dlsym(RTLD_DEFAULT,
	    "_ZN14IMSCallManager21sendCallStatusRequestERKNSt3__112basic_stringIcNS0_11char_traitsIcEENS0_9allocatorIcEEEE13UacCallStatusbb");
	bb_say("annibale: bb: rtp guard dlsym callq=%p sendst=%p\n", sym_callq, sym_sendst);
	if (sym_callq == NULL || sym_sendst == NULL) {
		bb_say("annibale: bb: libIPTelephony symbols unavailable (alias off)\n");
		return;
	}
	uintptr_t callq_pc = (uintptr_t)ptrauth_strip(sym_callq, ptrauth_key_function_pointer);
	uint32_t callq_insns[BB_IPT_CALL_QUEUE_INSNS];
	uint64_t getq_pc = 0, queue_slot = 0;
	if (!bb_read_exact((vm_address_t)callq_pc, callq_insns, sizeof(callq_insns))) {
		bb_say("annibale: bb: callOnImsQueue insn read failed (alias off)\n");
		return;
	}
	if (!bb_decode_call_queue_bl(callq_pc, callq_insns, &getq_pc)) {
		bb_say("annibale: bb: callOnImsQueue prologue mismatch at %p (alias off)\n", (void *)callq_pc);
		return;
	}
	uint32_t getq_insns[BB_IPT_GET_QUEUE_INSNS];
	bb_say("annibale: bb: rtp guard getQueue pc=0x%llx\n", (unsigned long long)getq_pc);
	if (!bb_read_exact((vm_address_t)getq_pc, getq_insns, sizeof(getq_insns))) {
		bb_say("annibale: bb: ims::getQueue insn read failed (alias off)\n");
		return;
	}
	if (!bb_decode_get_queue_slot(getq_pc, getq_insns, &queue_slot)) {
		bb_say("annibale: bb: ims::getQueue prologue mismatch at %p (alias off)\n", (void *)(uintptr_t)getq_pc);
		return;
	}
	uintptr_t sendst_pc = (uintptr_t)ptrauth_strip(sym_sendst, ptrauth_key_function_pointer);
	uint32_t sendst_insns[BB_IPT_SEND_STATUS_INSNS];
	uint64_t inst_pc = 0, mgr_slot = 0;
	bb_say("annibale: bb: rtp guard queue_slot=0x%llx sendst_pc=%p\n", (unsigned long long)queue_slot, (void *)sendst_pc);
	if (!bb_read_exact((vm_address_t)sendst_pc, sendst_insns, sizeof(sendst_insns))) {
		bb_say("annibale: bb: sendCallStatusRequest insn read failed (alias off)\n");
		return;
	}
	if (!bb_decode_send_status_bl(sendst_pc, sendst_insns, &inst_pc)) {
		bb_say("annibale: bb: sendCallStatusRequest prologue mismatch at %p (alias off)\n", (void *)sendst_pc);
		return;
	}
	uint32_t inst_insns[BB_IPT_INSTANCE_INSNS];
	bb_say("annibale: bb: rtp guard instance pc=0x%llx\n", (unsigned long long)inst_pc);
	if (!bb_read_exact((vm_address_t)inst_pc, inst_insns, sizeof(inst_insns))) {
		bb_say("annibale: bb: instance insn read failed (alias off)\n");
		return;
	}
	if (!bb_decode_instance_slot(inst_pc, inst_insns, &mgr_slot)) {
		bb_say("annibale: bb: IPTelephonyManager::instance prologue mismatch at %p (alias off)\n", (void *)(uintptr_t)inst_pc);
		return;
	}
	if (!bb_validate_slot_pair(mgr_slot, queue_slot)) {
		bb_say("annibale: bb: libIPTelephony slot span invalid (mgr=0x%llx queue=0x%llx; alias off)\n", (unsigned long long)mgr_slot, (unsigned long long)queue_slot);
		return;
	}
	typedef void (*rel_shared_fn_t)(void *);
	bb_release_shared = (rel_shared_fn_t)dlsym(RTLD_DEFAULT, "_ZNSt3__119__shared_weak_count16__release_sharedEv");
	bb_queue_slot = (volatile uintptr_t *)(uintptr_t)queue_slot;
	bb_mgr_slot = (volatile uintptr_t *)(uintptr_t)mgr_slot;
	__atomic_store_n(&bb_rtp_ready, 1, __ATOMIC_RELEASE);
	bb_say("annibale: bb: ipt rtp guard armed (queue_slot=0x%llx mgr_slot=0x%llx span=0x%llx rel=%p)\n", (unsigned long long)queue_slot, (unsigned long long)mgr_slot, (unsigned long long)(queue_slot - mgr_slot), (void *)bb_release_shared);
	bb_maybe_nudge_rtp(true);
}
static const char *
bb_executable_name(void)
{
	static char path[1024];
	uint32_t size = sizeof(path);
	char *slash;
	if (_NSGetExecutablePath(path, &size) != 0) {
		return NULL;
	}
	slash = strrchr(path, '/');
	return slash != NULL ? slash + 1 : path;
}

__attribute__((constructor))
static void
bb_init(void)
{
	const char *name = bb_executable_name();
	bb_say("annibale: bb: constructor entry pid=%d prog=%s\n", (int)getpid(), name != NULL ? name : "?");
	if (name == NULL || strcmp(name, "CommCenter") != 0) {
		bb_say("annibale: bb: constructor skip (not CommCenter)\n");
		return;
	}
	__atomic_store_n(&bb_active, 1, __ATOMIC_RELEASE);
	bb_say("annibale: bb: active=1, rtp guard init next\n");
	bb_init_rtp_guard();
	bb_say("annibale: bb: rtp guard init returned\n");
	__atomic_store_n(&bb_scalar_armed, 1, __ATOMIC_RELEASE);
	bb_say("annibale: bb: scalar landing armed, awaiting first hook\n");
	bb_say("annibale: bb: constructor done\n");
}

#else /* ANNIBALE_BB_HOST_TEST: implementations and tests live in inject_bb_host_test.c */
#endif
