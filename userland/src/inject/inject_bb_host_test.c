/*
 * Host tests for inject_bb.c. Built and run on the build host only, never on the device:
 *   clang -DANNIBALE_BB_HOST_TEST -fsanitize=address,undefined -Wall -Wextra -Werror \
 *       -g userland/src/inject/inject_bb_host_test.c -o inject_bb_host_test && ./inject_bb_host_test
 * The macro selects the mock CoreFoundation declarations in inject_bb.c; the mock
 * implementations and every test case live in this file.
 */
#define ANNIBALE_BB_HOST_TEST 1
#include "inject_bb.c"

/* Mock CoreFoundation: dictionaries and boolean singletons only */

static const char *bb_mock_strings[256];
static size_t bb_mock_string_count;

CFStringRef
bb_mock_intern(const char *text)
{
	for (size_t i = 0; i < bb_mock_string_count; i++) {
		if (strcmp(bb_mock_strings[i], text) == 0) {
			return bb_mock_strings[i];
		}
	}
	char *copy = malloc(strlen(text) + 1);

	strcpy(copy, text);
	bb_mock_strings[bb_mock_string_count++] = copy;
	return copy;
}

static bb_mock_obj_t *
bb_mock_new(int kind)
{
	bb_mock_obj_t *obj = calloc(1, sizeof(*obj));

	obj->kind = kind;
	obj->refs = 1;
	return obj;
}

CFTypeRef
CFRetain(CFTypeRef object)
{
	if (object != NULL && ((bb_mock_obj_t *)object)->kind == 1) {
		((bb_mock_obj_t *)object)->refs++;
	}
	return object;
}

void
CFRelease(CFTypeRef object)
{
	if (object == NULL) {
		return;
	}
	bb_mock_obj_t *obj = (bb_mock_obj_t *)object;

	if (obj->kind != 1) {
		return;
	}
	if (--obj->refs > 0) {
		return;
	}
	for (size_t i = 0; i < obj->npairs; i++) {
		CFRelease(obj->pairs[i].val);
	}
	free(obj->pairs);
	free(obj);
}

CFTypeID
CFGetTypeID(CFTypeRef object)
{
	if (object == NULL) {
		return 0;
	}
	return (CFTypeID)((bb_mock_obj_t *)object)->kind;
}

CFTypeID
CFDictionaryGetTypeID(void)
{
	return 1;
}

CFTypeRef
CFDictionaryGetValue(CFDictionaryRef dict, CFStringRef key)
{
	if (dict == NULL || dict->kind != 1) {
		return NULL;
	}
	for (size_t i = 0; i < dict->npairs; i++) {
		if (strcmp(dict->pairs[i].key, key) == 0) {
			return dict->pairs[i].val;
		}
	}
	return NULL;
}

static void
bb_mock_set_pair(bb_mock_obj_t *dict, const char *key, bb_mock_obj_t *val, bool retain)
{
	for (size_t i = 0; i < dict->npairs; i++) {
		if (strcmp(dict->pairs[i].key, key) == 0) {
			if (retain) {
				CFRetain(val);
			}
			CFRelease(dict->pairs[i].val);
			dict->pairs[i].val = val;
			return;
		}
	}
	if (dict->npairs == dict->cap) {
		dict->cap = dict->cap != 0u ? dict->cap * 2u : 8u;
		dict->pairs = realloc(dict->pairs, dict->cap * sizeof(*dict->pairs));
	}
	dict->pairs[dict->npairs].key = key;
	dict->pairs[dict->npairs].val = val;
	dict->npairs++;
	if (retain) {
		CFRetain(val);
	}
}

void
CFDictionarySetValue(CFMutableDictionaryRef dict, CFStringRef key, CFTypeRef val)
{
	if (dict != NULL && dict->kind == 1 && val != NULL) {
		bb_mock_set_pair(dict, key, (bb_mock_obj_t *)val, true);
	}
}

CFMutableDictionaryRef
CFDictionaryCreateMutableCopy(CFAllocatorRef alloc, CFIndex cap, CFDictionaryRef dict)
{
	(void)alloc;
	(void)cap;
	if (dict == NULL || dict->kind != 1) {
		return NULL;
	}
	bb_mock_obj_t *copy = bb_mock_new(1);

	for (size_t i = 0; i < dict->npairs; i++) {
		bb_mock_set_pair(copy, dict->pairs[i].key, dict->pairs[i].val, true);
	}
	return copy;
}

CFMutableDictionaryRef
CFDictionaryCreateMutable(CFAllocatorRef alloc, CFIndex cap, const void *key_callbacks, const void *val_callbacks)
{
	(void)alloc;
	(void)cap;
	(void)key_callbacks;
	(void)val_callbacks;
	return bb_mock_new(1);
}

/* Host tests */

#define ASSERT_TRUE(cond) \
	do { \
		if (!(cond)) { \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
			return 1; \
		} \
	} while (0)

static uint32_t
enc_adrp(uint64_t pc, uint64_t page, uint32_t rd)
{
	int64_t imm = (int64_t)((page - (pc & ~0xFFFuLL)) >> 12);
	uint32_t u = (uint32_t)imm & 0x1FFFFFu;

	return 0x90000000u | ((u & 3u) << 29) | (((u >> 2) & 0x7FFFFu) << 5) | rd;
}

static uint32_t
enc_add(uint32_t rd, uint32_t rn, uint32_t imm12)
{
	return 0x91000000u | (imm12 << 10) | (rn << 5) | rd;
}

static uint32_t
enc_ldr(uint32_t base, uint32_t rt, uint32_t rn, uint32_t imm12)
{
	return base | (imm12 << 10) | (rn << 5) | rt;
}

static uint32_t
enc_bl(uint64_t pc, uint64_t target)
{
	int64_t imm = (int64_t)(target - pc) / 4;

	return 0x94000000u | ((uint32_t)imm & 0x3FFFFFFu);
}

static void
make_framed(uint64_t pc, uint64_t page, uint32_t guard_off, uint32_t ldr_base, uint32_t val_imm12, uint32_t out[13])
{
	out[0] = 0xD503237Fu;
	out[1] = 0xA9BE4FF4u;
	out[2] = 0xA9017BFDu;
	out[3] = 0x910043FDu;
	out[4] = enc_adrp(pc + 16u, page, 8u);
	out[5] = enc_add(8u, 8u, guard_off);
	out[6] = 0x38BFC108u;
	out[7] = 0x36000008u | (5u << 5);
	out[8] = enc_adrp(pc + 32u, page, 8u);
	out[9] = enc_ldr(ldr_base, 0u, 8u, val_imm12);
	out[10] = 0xA9417BFDu;
	out[11] = 0xA8C24FF4u;
	out[12] = 0xD65F0FFFu;
}

static int
test_framed_scalar(void)
{
	struct bb_scalar_cache cache;
	uint32_t insns[13];
	uint32_t bad[13];

	/* supportedPDPContextCount at its DSC address: guard +0x288, value +0x280, width 8 */
	make_framed(0x1cde14468uLL, 0x1ed0ab000uLL, 0x288u, 0xF9400100u, 0x280u / 8u, insns);
	ASSERT_TRUE(bb_decode_framed_scalar(0x1cde14468uLL, insns, &cache));
	ASSERT_TRUE(cache.guard_addr == 0x1ed0ab288uLL && cache.value_addr == 0x1ed0ab280uLL && cache.value_width == 8u);
	/* getPacketFilteringVersion: guard +0xa08, value +0x988, width 4 */
	make_framed(0x1cde144e4uLL, 0x1ed0ab000uLL, 0xa08u, 0xB9400100u, 0x988u / 4u, insns);
	ASSERT_TRUE(bb_decode_framed_scalar(0x1cde144e4uLL, insns, &cache));
	ASSERT_TRUE(cache.guard_addr == 0x1ed0aba08uLL && cache.value_addr == 0x1ed0ab988uLL && cache.value_width == 4u);
	/* width 1 form */
	make_framed(0x1cde14468uLL, 0x1ed0ab000uLL, 0x700u, 0x39400100u, 0x701u, insns);
	ASSERT_TRUE(bb_decode_framed_scalar(0x1cde14468uLL, insns, &cache));
	ASSERT_TRUE(cache.value_addr == 0x1ed0ab701uLL && cache.value_width == 1u);
	/* every fixed word is load-bearing */
	for (unsigned i = 0; i < 13u; i++) {
		if (i == 4u || i == 5u || i == 7u || i == 8u || i == 9u) {
			continue;
		}
		memcpy(bad, insns, sizeof(bad));
		bad[i] ^= 1u;
		ASSERT_TRUE(!bb_decode_framed_scalar(0x1cde14468uLL, bad, &cache));
	}
	/* backward tbz is not the cache guard pattern */
	memcpy(bad, insns, sizeof(bad));
	bad[7] = 0x36000008u | (0x3FFDu << 5);
	ASSERT_TRUE(!bb_decode_framed_scalar(0x1cde14468uLL, bad, &cache));
	/* guard and value far apart: outside one data region, refuse */
	make_framed(0x1cde14468uLL, 0x1ed0ab000uLL, 0x100u, 0xF9400100u, 0x50u, insns);
	insns[8] = enc_adrp(0x1cde14468uLL + 32u, 0x1ed0ab000uLL + 0x21000uLL, 8u);
	ASSERT_TRUE(!bb_decode_framed_scalar(0x1cde14468uLL, insns, &cache));
	ASSERT_TRUE(!bb_decode_framed_scalar(0u, insns, &cache));
	ASSERT_TRUE(!bb_decode_framed_scalar(0x1cde14469uLL, insns, &cache));
	ASSERT_TRUE(!bb_decode_framed_scalar(0x1cde14468uLL, NULL, &cache));
	return 0;
}

static int
test_ipt_decoders(void)
{
	uint64_t target = 0, slot = 0, queue_slot = 0, mgr_slot = 0;
	uint32_t callq[8] = { 0xD503237Fu, 0xD100C3FFu, 0xA9014FF4u, 0xA9027BFDu,
		0x910083FDu, 0xAA0003F4u, 0x910023E8u, 0 };
	uint32_t getq[10] = { 0xD503237Fu, 0xA9BD57F6u, 0xA9014FF4u, 0xA9027BFDu, 0x910083FDu,
		0xAA0803F3u, 0, 0, 0, 0xF9000274u };
	uint32_t sendst[14] = { 0xD503237Fu, 0xD10283FFu, 0xA90757F6u, 0xA9084FF4u, 0xA9097BFDu,
		0x910243FDu, 0xAA0403F5u, 0xAA0303F6u, 0xAA0203F3u, 0xAA0103F4u, 0xB81D83A2u,
		0xD10103A8u, 0, 0xF85C03A0u };
	uint32_t inst[9] = { 0xD503237Fu, 0xD10103FFu, 0xA9024FF4u, 0xA9037BFDu, 0x9100C3FDu,
		0xAA0803F3u, 0, 0, 0 };

	callq[7] = enc_bl(0x20da315e0uLL + 28u, 0x20da31648uLL);
	ASSERT_TRUE(bb_decode_call_queue_bl(0x20da315e0uLL, callq, &target) && target == 0x20da31648uLL);
	getq[6] = enc_adrp(0x20da31648uLL + 24u, 0x280f64000uLL, 21u);
	getq[7] = enc_ldr(0xF94002B4u, 20u, 21u, 0xa60u / 8u);
	getq[8] = 0xB4000014u | (3u << 5);
	ASSERT_TRUE(bb_decode_get_queue_slot(0x20da31648uLL, getq, &queue_slot));
	ASSERT_TRUE(queue_slot == 0x280f64a60uLL);
	sendst[12] = enc_bl(0x20dafb30cuLL + 48u, 0x20da318ccuLL);
	ASSERT_TRUE(bb_decode_send_status_bl(0x20dafb30cuLL, sendst, &target) && target == 0x20da318ccuLL);
	inst[6] = enc_adrp(0x20da318ccuLL + 24u, 0x280f64000uLL, 20u);
	inst[7] = enc_ldr(0xF9400288u, 8u, 20u, 0xa40u / 8u);
	inst[8] = 0xB5000008u | (16u << 5);
	ASSERT_TRUE(bb_decode_instance_slot(0x20da318ccuLL, inst, &mgr_slot));
	ASSERT_TRUE(mgr_slot == 0x280f64a40uLL);
	ASSERT_TRUE(bb_validate_slot_pair(mgr_slot, queue_slot));
	ASSERT_TRUE(!bb_validate_slot_pair(queue_slot, mgr_slot));
	ASSERT_TRUE(!bb_validate_slot_pair(0u, queue_slot));
	/* corruptions refuse */
	uint32_t save = callq[1];

	callq[1] ^= 1u;
	ASSERT_TRUE(!bb_decode_call_queue_bl(0x20da315e0uLL, callq, &target));
	callq[1] = save;
	callq[7] = enc_add(0u, 0u, 0u);
	ASSERT_TRUE(!bb_decode_call_queue_bl(0x20da315e0uLL, callq, &target));
	getq[8] = 0xB4000014u | (0x7FFFEu << 5);
	ASSERT_TRUE(!bb_decode_get_queue_slot(0x20da31648uLL, getq, &slot));
	getq[8] = 0xB4000014u | (3u << 5);
	inst[5] ^= 1u;
	ASSERT_TRUE(!bb_decode_instance_slot(0x20da318ccuLL, inst, &slot));
	inst[5] = 0xAA0803F3u;
	sendst[13] ^= 1u;
	ASSERT_TRUE(!bb_decode_send_status_bl(0x20dafb30cuLL, sendst, &target));
	return 0;
}

static void *bb_test_allocs[64];
static size_t bb_test_alloc_count;

static void *
bb_test_alloc(size_t size)
{
	void *p = calloc(1, size);

	bb_test_allocs[bb_test_alloc_count++] = p;
	return p;
}

static void
bb_test_free_all(void)
{
	for (size_t i = 0; i < bb_test_alloc_count; i++) {
		free(bb_test_allocs[i]);
	}
	bb_test_alloc_count = 0;
}

static uint32_t bb_mock_release_calls;
static void *bb_mock_release_last;

static void
bb_mock_release(void *cntrl)
{
	bb_mock_release_calls++;
	bb_mock_release_last = cntrl;
}

static bb_ctrl_node_t *
bb_make_node(uint32_t key, uint32_t ctrl_type, int64_t owners)
{
	bb_ctrl_node_t *node = bb_test_alloc(sizeof(*node));
	uint8_t *ctrl = bb_test_alloc(0x48);
	bb_shared_cntrl_t *cntrl = bb_test_alloc(sizeof(*cntrl));

	*(uint32_t *)(ctrl + BB_CTRL_TYPE_OFF) = ctrl_type;
	cntrl->shared_owners = owners;
	node->key = key;
	node->ctrl_ptr = ctrl;
	node->ctrl_cntrl = cntrl;
	return node;
}

static int
test_rtp_alias(void)
{
	bb_alias_result_t res;

	bb_test_alloc_count = 0;
	bb_ctrl_node_t *ap = bb_make_node(BB_RTP_TYPE_AP, BB_RTP_TYPE_AP, 1);
	bb_ctrl_node_t *bb = bb_make_node(BB_RTP_TYPE_BASEBAND, BB_RTP_TYPE_BASEBAND, 0);

	bb->left = ap;
	bb_ctrl_map_t map = { ap, bb, 2 };
	void *old_bb_cntrl = bb->ctrl_cntrl;

	bb_mock_release_calls = 0;
	bb_mock_release_last = NULL;
	ASSERT_TRUE(bb_alias_rtp(&map, bb_mock_release, &res) == BB_ALIAS_APPLIED);
	ASSERT_TRUE(res.ap_ctrl == ap->ctrl_ptr && res.prev_bb_ctrl != ap->ctrl_ptr && res.released_prev);
	ASSERT_TRUE(bb->ctrl_ptr == ap->ctrl_ptr && bb->ctrl_cntrl == ap->ctrl_cntrl);
	ASSERT_TRUE(ap->ctrl_cntrl->shared_owners == 2);
	ASSERT_TRUE(bb_mock_release_calls == 1u && bb_mock_release_last == old_bb_cntrl);
	ASSERT_TRUE(bb_alias_rtp(&map, bb_mock_release, &res) == BB_ALIAS_ALREADY_DONE);
	ASSERT_TRUE(bb_mock_release_calls == 1u);
	bb_test_free_all();
	/* not ready: too few controllers, missing node, null map */
	ap = bb_make_node(BB_RTP_TYPE_AP, BB_RTP_TYPE_AP, 1);
	bb = bb_make_node(BB_RTP_TYPE_BASEBAND, BB_RTP_TYPE_BASEBAND, 0);
	bb->left = ap;
	bb_ctrl_map_t small = { ap, bb, 1 };

	ASSERT_TRUE(bb_alias_rtp(&small, bb_mock_release, &res) == BB_ALIAS_NOT_READY);
	small.size = 9;
	ASSERT_TRUE(bb_alias_rtp(&small, bb_mock_release, &res) == BB_ALIAS_INVALID_LAYOUT);
	small.size = 2;
	small.root = ap;
	ASSERT_TRUE(bb_alias_rtp(&small, bb_mock_release, &res) == BB_ALIAS_NOT_READY);
	ASSERT_TRUE(bb_alias_rtp(NULL, bb_mock_release, &res) == BB_ALIAS_NOT_READY);
	bb_test_free_all();
	/* invalid: AP controller type mismatch */
	ap = bb_make_node(BB_RTP_TYPE_AP, BB_RTP_TYPE_BASEBAND, 1);
	bb = bb_make_node(BB_RTP_TYPE_BASEBAND, BB_RTP_TYPE_BASEBAND, 0);
	bb->left = ap;
	bb_ctrl_map_t bad_type = { ap, bb, 2 };
	ASSERT_TRUE(bb_alias_rtp(&bad_type, bb_mock_release, &res) == BB_ALIAS_INVALID_LAYOUT);
	bb_test_free_all();
	/* invalid: negative owner count */
	ap = bb_make_node(BB_RTP_TYPE_AP, BB_RTP_TYPE_AP, -1);
	bb = bb_make_node(BB_RTP_TYPE_BASEBAND, BB_RTP_TYPE_BASEBAND, 0);
	bb->left = ap;
	bb_ctrl_map_t bad_owners = { ap, bb, 2 };
	ASSERT_TRUE(bb_alias_rtp(&bad_owners, bb_mock_release, &res) == BB_ALIAS_INVALID_LAYOUT);
	bb_test_free_all();
	/* invalid: tree cycle on the search path to an absent key */
	ap = bb_make_node(BB_RTP_TYPE_AP, BB_RTP_TYPE_AP, 1);
	ap->right = ap;
	bb_ctrl_map_t cyclic = { ap, ap, 2 };
	ASSERT_TRUE(bb_alias_rtp(&cyclic, bb_mock_release, &res) == BB_ALIAS_INVALID_LAYOUT);
	bb_test_free_all();
	/* applied without a release function */
	ap = bb_make_node(BB_RTP_TYPE_AP, BB_RTP_TYPE_AP, 0);
	bb = bb_make_node(BB_RTP_TYPE_BASEBAND, BB_RTP_TYPE_BASEBAND, 0);
	bb->left = ap;
	bb_ctrl_map_t no_rel = { ap, bb, 2 };
	ASSERT_TRUE(bb_alias_rtp(&no_rel, NULL, &res) == BB_ALIAS_APPLIED && !res.released_prev);
	bb_test_free_all();
	return 0;
}

static bool
bb_mock_orig_ap(bool is_wifi, bool is_ap_only, bool is_cs)
{
	return is_wifi || is_ap_only || !is_cs;
}

static int
test_should_use_ap(void)
{
	for (unsigned w = 0; w < 2u; w++) {
		for (unsigned a = 0; a < 2u; a++) {
			ASSERT_TRUE(bb_should_use_ap_decide(true, w != 0u, a != 0u, false, bb_mock_orig_ap));
			ASSERT_TRUE(!bb_should_use_ap_decide(true, w != 0u, a != 0u, true, bb_mock_orig_ap));
			ASSERT_TRUE(bb_should_use_ap_decide(false, w != 0u, a != 0u, false, bb_mock_orig_ap) ==
			    bb_mock_orig_ap(w != 0u, a != 0u, false));
			ASSERT_TRUE(bb_should_use_ap_decide(false, w != 0u, a != 0u, true, bb_mock_orig_ap) ==
			    bb_mock_orig_ap(w != 0u, a != 0u, true));
		}
	}
	ASSERT_TRUE(!bb_should_use_ap_decide(false, false, false, false, NULL));
	return 0;
}

static bb_mock_obj_t *
bb_mock_dict_new(void)
{
	return bb_mock_new(1);
}

static void
bb_mock_adopt(bb_mock_obj_t *dict, const char *key, bb_mock_obj_t *val)
{
	CFDictionarySetValue(dict, CFSTR(key), val);
	CFRelease(val);
}

static CFTypeRef
bb_mock_get(CFDictionaryRef dict, const char *key)
{
	return CFDictionaryGetValue(dict, CFSTR(key));
}

static bool
bb_mock_bool_is(CFTypeRef val, bool want)
{
	return val == (want ? kCFBooleanTrue : kCFBooleanFalse);
}

static bb_mock_obj_t *
bb_make_ims_root(bool with_sms, bool sms_as_dict)
{
	bb_mock_obj_t *voap = bb_mock_dict_new();

	bb_mock_adopt(voap, "EnableAPOnlyMode", (bb_mock_obj_t *)kCFBooleanFalse);
	bb_mock_adopt(voap, "Sibling", (bb_mock_obj_t *)kCFBooleanTrue);
	bb_mock_obj_t *media = bb_mock_dict_new();

	bb_mock_adopt(media, "VoiceOnAP", voap);
	bb_mock_obj_t *internal = bb_mock_dict_new();

	bb_mock_adopt(internal, "UseAPMediaStack", (bb_mock_obj_t *)kCFBooleanFalse);
	bb_mock_adopt(internal, "AllowRTPStackHandover", (bb_mock_obj_t *)kCFBooleanTrue);
	bb_mock_adopt(internal, "Sibling", (bb_mock_obj_t *)kCFBooleanTrue);
	bb_mock_obj_t *ims = bb_mock_dict_new();

	bb_mock_adopt(ims, "Media", media);
	bb_mock_adopt(ims, "Internal", internal);
	bb_mock_adopt(ims, "OtherIMSKey", (bb_mock_obj_t *)kCFBooleanTrue);
	if (with_sms) {
		if (sms_as_dict) {
			bb_mock_obj_t *sms = bb_mock_dict_new();

			bb_mock_adopt(sms, "TransportFallback", (bb_mock_obj_t *)kCFBooleanFalse);
			bb_mock_adopt(sms, "Sibling", (bb_mock_obj_t *)kCFBooleanTrue);
			bb_mock_adopt(ims, "SMS", sms);
		} else {
			bb_mock_adopt(ims, "SMS", (bb_mock_obj_t *)kCFBooleanTrue);
		}
	}
	bb_mock_obj_t *root = bb_mock_dict_new();

	bb_mock_adopt(root, "IMSConfig", ims);
	bb_mock_adopt(root, "OtherRoot", (bb_mock_obj_t *)kCFBooleanTrue);
	return root;
}

static int
test_ims_patch(void)
{
	__atomic_store_n(&bb_active, 1, __ATOMIC_RELEASE);
	/* full patch: flips applied, siblings kept, original kept by the retained reference */
	bb_mock_obj_t *root = bb_make_ims_root(true, true);
	int patch_entry_before = bb_patch_entry_count;
	CFTypeRef held = CFRetain(root);
	CFTypeRef out = bb_patch_ims_config_plist(root, "test");

	/* entry gate counter advances in both build modes; the patch function itself is retained either way */
	ASSERT_TRUE(bb_patch_entry_count > patch_entry_before);

	ASSERT_TRUE(out != (CFTypeRef)root);
	CFDictionaryRef ims = (CFDictionaryRef)bb_mock_get((CFDictionaryRef)out, "IMSConfig");
	CFDictionaryRef media = (CFDictionaryRef)bb_mock_get(ims, "Media");
	CFDictionaryRef voap = (CFDictionaryRef)bb_mock_get(media, "VoiceOnAP");
	CFDictionaryRef internal = (CFDictionaryRef)bb_mock_get(ims, "Internal");
	CFDictionaryRef sms = (CFDictionaryRef)bb_mock_get(ims, "SMS");

	ASSERT_TRUE(bb_mock_bool_is(bb_mock_get(voap, "EnableAPOnlyMode"), true));
	ASSERT_TRUE(bb_mock_bool_is(bb_mock_get(voap, "Sibling"), true));
	ASSERT_TRUE(bb_mock_bool_is(bb_mock_get(internal, "UseAPMediaStack"), true));
	ASSERT_TRUE(bb_mock_bool_is(bb_mock_get(internal, "AllowRTPStackHandover"), false));
	ASSERT_TRUE(bb_mock_bool_is(bb_mock_get(internal, "Sibling"), true));
	/* CommCenter reads SMSSettings/TransportFallback, not IMSConfig/SMS/TransportFallback: keep SMS untouched */
	ASSERT_TRUE(bb_mock_bool_is(bb_mock_get(sms, "TransportFallback"), false));
	ASSERT_TRUE(bb_mock_bool_is(bb_mock_get(sms, "Sibling"), true));
	ASSERT_TRUE(bb_mock_bool_is(bb_mock_get(ims, "OtherIMSKey"), true));
	ASSERT_TRUE(bb_mock_bool_is(bb_mock_get((CFDictionaryRef)out, "OtherRoot"), true));
	CFDictionaryRef orig_ims = (CFDictionaryRef)bb_mock_get((CFDictionaryRef)held, "IMSConfig");
	CFDictionaryRef orig_voap = (CFDictionaryRef)bb_mock_get((CFDictionaryRef)bb_mock_get(orig_ims, "Media"), "VoiceOnAP");

	ASSERT_TRUE(bb_mock_bool_is(bb_mock_get(orig_voap, "EnableAPOnlyMode"), false));
	CFRelease(out);
	CFRelease(held);
	/* no SMS subdictionary: none is created, AP keys still flip */
	root = bb_make_ims_root(false, false);
	out = bb_patch_ims_config_plist(root, "test");
	ASSERT_TRUE(out != (CFTypeRef)root);
	ims = (CFDictionaryRef)bb_mock_get((CFDictionaryRef)out, "IMSConfig");
	ASSERT_TRUE(bb_mock_get(ims, "SMS") == NULL);
	ASSERT_TRUE(bb_ims_ap_already_patched(ims));
	CFRelease(out);
	/* SMS present as a non-dictionary: left alone, AP keys flip */
	root = bb_make_ims_root(true, false);
	out = bb_patch_ims_config_plist(root, "test");
	ASSERT_TRUE(out != (CFTypeRef)root);
	ims = (CFDictionaryRef)bb_mock_get((CFDictionaryRef)out, "IMSConfig");
	ASSERT_TRUE(bb_mock_bool_is(bb_mock_get(ims, "SMS"), true));
	ASSERT_TRUE(bb_ims_ap_already_patched(ims));
	CFRelease(out);
	/* already patched: same pointer back, zero copies */
	root = bb_make_ims_root(true, true);
	out = bb_patch_ims_config_plist(root, "test");
	ASSERT_TRUE(out != (CFTypeRef)root);
	CFTypeRef held2 = CFRetain(out);
	CFTypeRef again = bb_patch_ims_config_plist(out, "test");

	ASSERT_TRUE(again == out);
	CFRelease(again);
	CFRelease(held2);
	/* inside carrier signature verification: untouched */
	bb_verify_enter();
	root = bb_make_ims_root(true, true);
	out = bb_patch_ims_config_plist(root, "test");
	ASSERT_TRUE(out == (CFTypeRef)root);
	bb_verify_leave();
	CFRelease(out);
	/* passthrough shapes: non-dictionary, missing IMSConfig, non-dictionary IMSConfig, inactive */
	out = bb_patch_ims_config_plist(kCFBooleanTrue, "test");
	ASSERT_TRUE(out == kCFBooleanTrue);
	bb_mock_obj_t *plain = bb_mock_dict_new();

	bb_mock_adopt(plain, "Other", (bb_mock_obj_t *)kCFBooleanTrue);
	out = bb_patch_ims_config_plist(plain, "test");
	ASSERT_TRUE(out == (CFTypeRef)plain);
	CFRelease(out);
	bb_mock_obj_t *bad_ims = bb_mock_dict_new();

	bb_mock_adopt(bad_ims, "IMSConfig", (bb_mock_obj_t *)kCFBooleanTrue);
	out = bb_patch_ims_config_plist(bad_ims, "test");
	ASSERT_TRUE(out == (CFTypeRef)bad_ims);
	CFRelease(out);
	__atomic_store_n(&bb_active, 0, __ATOMIC_RELEASE);
	root = bb_make_ims_root(true, true);
	out = bb_patch_ims_config_plist(root, "test");
	ASSERT_TRUE(out == (CFTypeRef)root);
	CFRelease(out);
	__atomic_store_n(&bb_active, 1, __ATOMIC_RELEASE);
	return 0;
}

/* Fake mem_ops over a local arena: checked copies, programmable protect/write/read failures. */

static _Alignas(4096) uint8_t bb_fake_buf[8192];
static int bb_fake_protect_calls;
static int bb_fake_protect_fail_on;
static int bb_fake_write_fail;
static int bb_fake_read_fail;
static uint64_t bb_fake_orig_calls;

static bool
bb_fake_bounds(bb_address_t addr, bb_size_t size)
{
	bb_address_t base = (bb_address_t)(uintptr_t)bb_fake_buf;

	return addr >= base && (addr - base) <= (bb_address_t)sizeof(bb_fake_buf) &&
	    size <= (bb_size_t)sizeof(bb_fake_buf) - (bb_size_t)(addr - base);
}

static bb_kern_return_t
bb_fake_read(bb_address_t addr, void *buf, bb_size_t size, bb_size_t *copied)
{
	if (bb_fake_read_fail || !bb_fake_bounds(addr, size)) {
		return 1;
	}
	memcpy(buf, (const void *)(uintptr_t)addr, size);
	*copied = size;
	return KERN_SUCCESS;
}

static bb_kern_return_t
bb_fake_write(bb_address_t addr, const void *buf, bb_size_t size)
{
	if (bb_fake_write_fail || !bb_fake_bounds(addr, size)) {
		return 1;
	}
	memcpy((void *)(uintptr_t)addr, buf, size);
	return KERN_SUCCESS;
}

static bb_kern_return_t
bb_fake_protect(bb_address_t addr, bb_size_t size, bb_prot_t prot)
{
	(void)addr;
	(void)size;
	(void)prot;
	bb_fake_protect_calls++;
	return bb_fake_protect_calls == bb_fake_protect_fail_on ? 1 : KERN_SUCCESS;
}

static const struct bb_mem_ops bb_fake_ops = { bb_fake_read, bb_fake_write, bb_fake_protect };

static uint64_t
bb_fake_setup(uint8_t width)
{
	uint32_t insns[13];
	uint64_t base = (uint64_t)(uintptr_t)bb_fake_buf;
	uint64_t fn_pc = base + 0x100u;

	memset(bb_fake_buf, 0, sizeof(bb_fake_buf));
	bb_fake_protect_calls = 0;
	bb_fake_protect_fail_on = 0;
	bb_fake_write_fail = 0;
	bb_fake_read_fail = 0;
	bb_fake_orig_calls = 0;
	make_framed(fn_pc, base, 0x200u, width == 8u ? 0xF9400100u : 0xB9400100u, 0x208u / width, insns);
	memcpy(bb_fake_buf + 0x100, insns, sizeof(insns));
	return fn_pc;
}

static uint64_t
bb_fake_value(void)
{
	uint64_t v = 0;

	memcpy(&v, bb_fake_buf + 0x208, sizeof(v));
	return v;
}

/* simulated originals: initialization side effects land on guard byte and cached value */
static uint64_t
bb_fake_getter8(void)
{
	uint64_t stock = 10;

	bb_fake_orig_calls++;
	bb_fake_buf[0x200] = 0x03u;
	memcpy(bb_fake_buf + 0x208, &stock, sizeof(stock));
	return stock;
}

static uint32_t
bb_fake_getter4(void)
{
	uint64_t stock = 10;

	bb_fake_orig_calls++;
	bb_fake_buf[0x200] = 0x01u;
	memcpy(bb_fake_buf + 0x208, &stock, sizeof(stock));
	return 3;
}

static int
test_scalar_landing(void)
{
	uint64_t fn_pc;

	if (bb_land_wanted(ANNIBALE_BB_LAND_MASK, true)) {
		int claimed = 0;

		/* PDP direct-write: original never called, value and guard bit both land (guard preset 0x02 -> 0x03) */
		fn_pc = bb_fake_setup(8u);
		bb_fake_buf[0x200] = 0x02u;
		ASSERT_TRUE(bb_claim_landing(&claimed));
		ASSERT_TRUE(bb_land_scalar(&bb_fake_ops, 4096u, fn_pc, (void *)&bb_fake_getter8, "fakePDP", 8u, 4uLL, true));
		ASSERT_TRUE(bb_fake_orig_calls == 0u && bb_fake_value() == 4uLL && bb_fake_buf[0x200] == 0x03u);
		/* second trigger does not claim again */
		ASSERT_TRUE(!bb_claim_landing(&claimed));
		ASSERT_TRUE(bb_fake_orig_calls == 0u);
		/* protect failure on the direct-write path: both slots untouched */
		claimed = 0;
		fn_pc = bb_fake_setup(8u);
		bb_fake_buf[0x200] = 0x02u;
		uint64_t ten = 10;
		memcpy(bb_fake_buf + 0x208, &ten, sizeof(ten));
		ASSERT_TRUE(bb_claim_landing(&claimed));
		bb_fake_protect_fail_on = 1;
		ASSERT_TRUE(!bb_land_scalar(&bb_fake_ops, 4096u, fn_pc, (void *)&bb_fake_getter8, "fakePDP", 8u, 4uLL, true));
		ASSERT_TRUE(bb_fake_orig_calls == 0u && bb_fake_value() == 10uLL && bb_fake_buf[0x200] == 0x02u);
		/* insn read failure at decode: original never called */
		fn_pc = bb_fake_setup(8u);
		bb_fake_read_fail = 1;
		ASSERT_TRUE(!bb_land_scalar(&bb_fake_ops, 4096u, fn_pc, (void *)&bb_fake_getter8, "fakePDP", 8u, 4uLL, true));
		ASSERT_TRUE(bb_fake_orig_calls == 0u && bb_fake_protect_calls == 0);
	}
	if (bb_land_wanted(ANNIBALE_BB_LAND_MASK, false)) {
		int claimed = 0;

		/* packet filtering call-first: original called once, value lands 0, guard byte untouched */
		fn_pc = bb_fake_setup(4u);
		ASSERT_TRUE(bb_claim_landing(&claimed));
		ASSERT_TRUE(bb_land_scalar(&bb_fake_ops, 4096u, fn_pc, (void *)&bb_fake_getter4, "fakePKT", 4u, 0uLL, false));
		ASSERT_TRUE(bb_fake_orig_calls == 1u && (uint32_t)bb_fake_value() == 0u && bb_fake_buf[0x200] == 0x01u);
		/* protect failure on the call-first path: value and guard untouched, test process alive */
		claimed = 0;
		fn_pc = bb_fake_setup(4u);
		ASSERT_TRUE(bb_claim_landing(&claimed));
		bb_fake_protect_fail_on = 1;
		ASSERT_TRUE(!bb_land_scalar(&bb_fake_ops, 4096u, fn_pc, (void *)&bb_fake_getter4, "fakePKT", 4u, 0uLL, false));
		ASSERT_TRUE(bb_fake_orig_calls == 1u && bb_fake_value() == 10uLL && bb_fake_buf[0x200] == 0x01u);
		/* write failure on the call-first path: same survival shape */
		claimed = 0;
		fn_pc = bb_fake_setup(4u);
		ASSERT_TRUE(bb_claim_landing(&claimed));
		bb_fake_write_fail = 1;
		ASSERT_TRUE(!bb_land_scalar(&bb_fake_ops, 4096u, fn_pc, (void *)&bb_fake_getter4, "fakePKT", 4u, 0uLL, false));
		ASSERT_TRUE(bb_fake_orig_calls == 1u && bb_fake_value() == 10uLL && bb_fake_buf[0x200] == 0x01u);
		/* corrupted prologue: decode refusal before any call or protect */
		fn_pc = bb_fake_setup(4u);
		bb_fake_buf[0x104] ^= 1u;
		ASSERT_TRUE(!bb_land_scalar(&bb_fake_ops, 4096u, fn_pc, (void *)&bb_fake_getter4, "fakePKT", 4u, 0uLL, false));
		ASSERT_TRUE(bb_fake_orig_calls == 0u && bb_fake_protect_calls == 0);
		/* width mismatch: refused at decode */
		fn_pc = bb_fake_setup(8u);
		ASSERT_TRUE(!bb_land_scalar(&bb_fake_ops, 4096u, fn_pc, (void *)&bb_fake_getter8, "fakePKT", 4u, 0uLL, false));
		ASSERT_TRUE(bb_fake_orig_calls == 0u && bb_fake_protect_calls == 0);
	}
	if (!bb_land_wanted(ANNIBALE_BB_LAND_MASK, false) && !bb_land_wanted(ANNIBALE_BB_LAND_MASK, true)) {
		/* mask 0 (default): neither landing runs, originals never called */
		ASSERT_TRUE(bb_fake_orig_calls == 0u);
		ASSERT_TRUE(bb_fake_protect_calls == 0);
	}
	return 0;
}

static int
test_land_mask(void)
{
	ASSERT_TRUE(!bb_land_wanted(0, false) && !bb_land_wanted(0, true));
	ASSERT_TRUE(bb_land_wanted(1, false) && !bb_land_wanted(1, true));
	ASSERT_TRUE(!bb_land_wanted(2, false) && bb_land_wanted(2, true));
	ASSERT_TRUE(bb_land_wanted(3, false) && bb_land_wanted(3, true));
	return 0;
}

int
main(void)
{
	if (test_framed_scalar() != 0 || test_ipt_decoders() != 0 || test_rtp_alias() != 0 ||
	    test_should_use_ap() != 0 || test_ims_patch() != 0 || test_scalar_landing() != 0 || test_land_mask() != 0) {
		return 1;
	}
#ifdef ANNIBALE_BB_NO_INTERPOSE
	printf("[PASS] inject_bb host tests, no-interpose isolation mode (framed scalar, IPT slots, RTP alias, AP decide, IMSConfig patch, scalar landing, land-mask=%d)\n", ANNIBALE_BB_LAND_MASK);
#else
	printf("[PASS] inject_bb host tests (framed scalar, IPT slots, RTP alias, AP decide, IMSConfig patch, scalar landing, land-mask=%d)\n", ANNIBALE_BB_LAND_MASK);
#endif
	return 0;
}
