/*
 * fptool.c - Diagnostic and verification CLI for /dev/annibale-fp
 * (Qualcomm QFS4008 ultrasonic under-display Touch ID driver on REDMI K90).
 */

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "annibale_fp.h"

static volatile sig_atomic_t g_interrupted = 0;
static int g_fp_fd = -1;

static void
on_sigint(int sig)
{
	(void)sig;
	g_interrupted = 1;
	if (g_fp_fd >= 0) {
		(void)ioctl(g_fp_fd, ANNIBALE_FP_IOC_CANCEL);
	}
}

static void
format_uuid(const uint8_t u[16], char out[37])
{
	snprintf(out, 37,
	    "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
	    u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7],
	    u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
}

static void
gen_random_uuid(uint8_t u[16])
{
	arc4random_buf(u, 16);
	u[6] = (uint8_t)((u[6] & 0x0fu) | 0x40u);
	u[8] = (uint8_t)((u[8] & 0x3fu) | 0x80u);
}

static int
open_fp_dev(void)
{
	(void)mkdir("/private/var/annibale", 0755);
	(void)mkdir("/private/var/annibale/fingerprint", 0700);
	(void)chmod("/private/var/annibale/fingerprint", 0700);

	int fd = open(ANNIBALE_FP_DEVICE, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		fprintf(stderr, "fptool: open(%s): %s (errno=%d)\n",
		    ANNIBALE_FP_DEVICE, strerror(errno), errno);
		return -1;
	}
	g_fp_fd = fd;
	return fd;
}

static int
cmd_status(int fd)
{
	struct annibale_fp_status st;
	memset(&st, 0, sizeof(st));
	if (ioctl(fd, ANNIBALE_FP_IOC_GET_STATUS, &st) != 0) {
		fprintf(stderr, "fptool: GET_STATUS failed: %s\n", strerror(errno));
		return 1;
	}
	printf("version=%u powered=%u fw_open=%u km_ready=%u gk_ready=%u panel_on=%u\n",
	    st.version, st.powered, st.fw_open, st.km_ready, st.gk_ready, st.panel_on);
	printf("fod_down=%u fod_px=(%u,%u) target_box=(%u,%u)-(%u,%u)\n",
	    st.fod_down, st.fod_px, st.fod_py,
	    ANNIBALE_FP_FOD_X0, ANNIBALE_FP_FOD_Y0, ANNIBALE_FP_FOD_X1, ANNIBALE_FP_FOD_Y1);
	printf("gpio164=(cfg:0x%x,io:0x%x) gpio85=(cfg:0x%x,io:0x%x)\n",
	    st.gpio164_cfg, st.gpio164_io, st.gpio85_cfg, st.gpio85_io);
	printf("identities=%u active_op=%u last_ta=%d last_errno=%d\n",
	    st.identity_count, st.active_op, st.last_ta_status, st.last_errno);
	printf("chip_id=0x%" PRIx64 " gk_sid=0x%" PRIx64 " authenticator_id=0x%" PRIx64 "\n",
	    st.chip_id, st.gk_sid, st.authenticator_id);
	return 0;
}

static int
cmd_probe(int fd)
{
	struct annibale_fp_probe_res pr;
	memset(&pr, 0, sizeof(pr));
	if (ioctl(fd, ANNIBALE_FP_IOC_PROBE, &pr) != 0) {
		fprintf(stderr, "fptool: PROBE failed: %s (open_fw=%d enc_key=%d storage=%d)\n",
		    strerror(errno), pr.open_fw_status, pr.enc_key_status, pr.storage_status);
		return 1;
	}
	printf("probe: OK\n");
	printf("  fpapp_ok=%u fpapp_chip_id=0x%" PRIx64 "\n", pr.fpapp_ok, pr.fpapp_chip_id);
	printf("  open_fw=%d bge=%d enc_key=%d storage=%d retrieve=%d\n",
	    pr.open_fw_status, pr.bge_status, pr.enc_key_status,
	    pr.storage_status, pr.retrieve_status);
	printf("  authenticator_id=0x%" PRIx64 " ta_fingers=%u synced_identities=%u\n",
	    pr.authenticator_id, pr.ta_finger_count, pr.synced_identities);
	return 0;
}

static int
cmd_token_test(int fd)
{
	struct annibale_fp_token_test tt;
	memset(&tt, 0, sizeof(tt));
	int rc = ioctl(fd, ANNIBALE_FP_IOC_TOKEN_TEST, &tt);
	int saved_err = errno;
	printf("token-test: %s\n", rc == 0 ? "PASS" : "FAIL");
	printf("  hmac_share=%d enc_key=%d gk=%d (gk_sid=0x%" PRIx64 ")\n",
	    tt.hmac_share_status, tt.enc_key_status, tt.gk_status, tt.gk_sid);
	printf("  challenge=0x%" PRIx64 " gen_challenge=%d verify_auth=%d revoke=%d\n",
	    tt.challenge, tt.gen_challenge_status, tt.verify_auth_status, tt.revoke_status);
	if (rc != 0) {
		fprintf(stderr, "fptool: TOKEN_TEST failed: %s (errno=%d)\n",
		    strerror(saved_err), saved_err);
		return 1;
	}
	return 0;
}

static int
cmd_list(int fd)
{
	struct annibale_fp_list list;
	memset(&list, 0, sizeof(list));
	if (ioctl(fd, ANNIBALE_FP_IOC_LIST, &list) != 0) {
		fprintf(stderr, "fptool: LIST failed: %s\n", strerror(errno));
		return 1;
	}
	printf("enrolled identities: %u / %u\n", list.count, ANNIBALE_FP_MAX_IDENTITIES);
	for (uint32_t i = 0; i < list.count && i < ANNIBALE_FP_MAX_IDENTITIES; i++) {
		char uuid_s[37];
		format_uuid(list.items[i].uuid, uuid_s);
		printf("  [%u] slot=%u uid=%u uuid=%s name=\"%s\"\n",
		    i, list.items[i].slot_id, list.items[i].uid, uuid_s, list.items[i].name);
	}
	return 0;
}

static int
cmd_enroll(int fd, const char *name)
{
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_sigint;
	sigaction(SIGINT, &sa, NULL);

	struct annibale_fp_enroll_begin eb;
	memset(&eb, 0, sizeof(eb));
	eb.uid = 501u;
	gen_random_uuid(eb.uuid);
	strlcpy(eb.name, (name && name[0]) ? name : "Finger", sizeof(eb.name));
	if (ioctl(fd, ANNIBALE_FP_IOC_ENROLL_BEGIN, &eb) != 0) {
		fprintf(stderr, "fptool: ENROLL_BEGIN failed: %s (ta=%d)\n",
		    strerror(errno), eb.ta_status);
		return 1;
	}
	char uuid_s[37];
	format_uuid(eb.uuid, uuid_s);
	printf("enroll started: slot=%u uid=%u uuid=%s name=\"%s\"\n",
	    eb.slot_id_out, eb.uid, uuid_s, eb.name);
	printf("place and lift finger on FOD target (%u..%u, %u..%u)...\n",
	    ANNIBALE_FP_FOD_X0, ANNIBALE_FP_FOD_X1, ANNIBALE_FP_FOD_Y0, ANNIBALE_FP_FOD_Y1);
	fflush(stdout);

	uint32_t step_num = 0;
	while (!g_interrupted) {
		struct annibale_fp_enroll_step es;
		memset(&es, 0, sizeof(es));
		es.timeout_ms = 5000u;
		es.wait_finger = 1u;
		if (ioctl(fd, ANNIBALE_FP_IOC_ENROLL_STEP, &es) != 0) {
			if (errno == ETIMEDOUT || errno == EAGAIN) {
				continue;
			}
			if (errno == ECANCELED || g_interrupted) {
				printf("enroll canceled.\n");
				return 130;
			}
			fprintf(stderr, "fptool: ENROLL_STEP failed: %s (ta=%d)\n",
			    strerror(errno), es.ta_status);
			return 1;
		}
		step_num++;
		printf("  step %u: ta=%d code=%d remaining=%u/%u done=%u committed=%u\n",
		    step_num, es.ta_status, es.capture_code,
		    es.steps_remaining, es.total_steps, es.done, es.committed);
		fflush(stdout);
		if (es.done && es.committed) {
			printf("enroll complete: slot=%u\n", eb.slot_id_out);
			return 0;
		}
		usleep(250000);
	}
	(void)ioctl(fd, ANNIBALE_FP_IOC_CANCEL);
	return 130;
}

static int
cmd_match(int fd, uint32_t timeout_ms)
{
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_sigint;
	sigaction(SIGINT, &sa, NULL);

	struct annibale_fp_match_req mr;
	memset(&mr, 0, sizeof(mr));
	mr.uid = 501u;
	mr.timeout_ms = timeout_ms ? timeout_ms : 10000u;
	mr.wait_finger = 1u;
	mr.for_unlock = 0u;
	mr.for_credential_set = 0u;

	printf("waiting up to %u ms for finger on FOD zone...\n", mr.timeout_ms);
	fflush(stdout);
	if (ioctl(fd, ANNIBALE_FP_IOC_MATCH, &mr) != 0) {
		fprintf(stderr, "fptool: MATCH failed: %s (ta=%d match_status=%d)\n",
		    strerror(errno), mr.ta_status, mr.match_status);
		return 1;
	}
	if (mr.match_status == 1) {
		char uuid_s[37];
		format_uuid(mr.matched.uuid, uuid_s);
		printf("MATCHED: slot=%u uid=%u uuid=%s name=\"%s\" (bio_unlock=%u acm=%u)\n",
		    mr.matched.slot_id, mr.matched.uid, uuid_s, mr.matched.name,
		    mr.bio_unlock_armed, mr.acm_granted);
		return 0;
	}
	printf("NO MATCH: match_status=%d ta=%d\n", mr.match_status, mr.ta_status);
	return 2;
}

static int
cmd_delete(int fd, const char *arg)
{
	struct annibale_fp_delete_req req;
	memset(&req, 0, sizeof(req));
	if (strcmp(arg, "all") == 0) {
		req.mode = ANNIBALE_FP_DELETE_ALL;
	} else {
		char *end = NULL;
		unsigned long slot = strtoul(arg, &end, 10);
		if (end == arg || *end != '\0' || slot < 1 || slot > ANNIBALE_FP_MAX_IDENTITIES) {
			fprintf(stderr, "fptool: delete expects slot 1..%u or 'all'\n",
			    ANNIBALE_FP_MAX_IDENTITIES);
			return 1;
		}
		req.mode = ANNIBALE_FP_DELETE_BY_SLOT;
		req.slot_id = (uint32_t)slot;
	}
	if (ioctl(fd, ANNIBALE_FP_IOC_DELETE, &req) != 0) {
		fprintf(stderr, "fptool: DELETE failed: %s (ta=%d)\n",
		    strerror(errno), req.ta_status);
		return 1;
	}
	printf("delete(%s): OK (ta=%d)\n", arg, req.ta_status);
	return 0;
}

static int
cmd_wait_finger(int fd, uint32_t timeout_ms)
{
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_sigint;
	sigaction(SIGINT, &sa, NULL);

	uint32_t arg = timeout_ms ? timeout_ms : 10000u;
	if (ioctl(fd, ANNIBALE_FP_IOC_WAIT_FINGER, &arg) != 0) {
		fprintf(stderr, "fptool: WAIT_FINGER failed: %s\n", strerror(errno));
		return 1;
	}
	printf("wait-finger: detected=%u\n", arg);
	return 0;
}

static void
usage(void)
{
	fprintf(stderr,
	    "usage: fptool <command> [args]\n"
	    "  status                query driver/GPIO/session state\n"
	    "  probe                 power sensor, verify QFS4008 SPI ID & fingerpr_ann framework\n"
	    "  token-test            verify keymaster64 uid=501 auth_token -> fingerpr_ann cmd 312\n"
	    "  list                  list enrolled fingerprint identities\n"
	    "  enroll [name]         enroll a fingerprint in uid=501\n"
	    "  match [timeout_ms]    capture and match one finger press\n"
	    "  delete <1..5|all>     remove one slot or all enrolled templates\n"
	    "  wait-finger [ms]      wait for touch inside FOD target box\n"
	    "  cancel                cancel active operation\n"
	    "  drop-unlock           drop any armed biometric unlock state\n");
}

int
main(int argc, char **argv)
{
	if (argc < 2) {
		usage();
		return 2;
	}
	const char *sub = argv[1];
	if (strcmp(sub, "-h") == 0 || strcmp(sub, "--help") == 0) {
		usage();
		return 0;
	}

	int fd = open_fp_dev();
	if (fd < 0) {
		return 1;
	}

	int rc = 0;
	if (strcmp(sub, "status") == 0) {
		rc = cmd_status(fd);
	} else if (strcmp(sub, "probe") == 0) {
		rc = cmd_probe(fd);
	} else if (strcmp(sub, "token-test") == 0) {
		rc = cmd_token_test(fd);
	} else if (strcmp(sub, "list") == 0) {
		rc = cmd_list(fd);
	} else if (strcmp(sub, "enroll") == 0) {
		rc = cmd_enroll(fd, argc >= 3 ? argv[2] : "Finger");
	} else if (strcmp(sub, "match") == 0) {
		uint32_t ms = argc >= 3 ? (uint32_t)strtoul(argv[2], NULL, 10) : 10000u;
		rc = cmd_match(fd, ms);
	} else if (strcmp(sub, "delete") == 0) {
		if (argc < 3) {
			usage();
			rc = 2;
		} else {
			rc = cmd_delete(fd, argv[2]);
		}
	} else if (strcmp(sub, "wait-finger") == 0) {
		uint32_t ms = argc >= 3 ? (uint32_t)strtoul(argv[2], NULL, 10) : 10000u;
		rc = cmd_wait_finger(fd, ms);
	} else if (strcmp(sub, "cancel") == 0) {
		rc = ioctl(fd, ANNIBALE_FP_IOC_CANCEL) == 0 ? 0 : 1;
		if (rc == 0) printf("cancel: OK\n");
	} else if (strcmp(sub, "drop-unlock") == 0) {
		rc = ioctl(fd, ANNIBALE_FP_IOC_DROP_UNLOCK) == 0 ? 0 : 1;
		if (rc == 0) printf("drop-unlock: OK\n");
	} else {
		usage();
		rc = 2;
	}

	g_fp_fd = -1;
	close(fd);
	return rc;
}
