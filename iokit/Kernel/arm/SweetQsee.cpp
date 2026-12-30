/*
 * sapphire 0248: the QSEE (TrustZone app OS) client, milestone 1 of the Goodix in-display
 * fingerprint sensor (research/fingerprint-goodix-tz.md, fingerprint-hw.md).
 *
 * The legacy QSEECom SCM calls, as Linux qseecom.c issues them through qcom_scm_qseecom_call():
 *   QSEE version (SIP 0x42000603, feature 10) and the whitelist feature (feature 15);
 *   APP_LOOKUP "keymaster64" (loaded by UEFI: proves the QSEOS call path) and "goodixfp";
 *   the sensor powered (PM6125 L9 vote, gpio65 high, gpio104 reset pulse, xiaomi_fp.ko timing);
 *   APP_START goodixfp from the modem partition (goodixfp.mdt + b00..b07 back to back, ~11.3 MB);
 *   SENSOR PRE_DETECT (1002,0) and DETECT_SENSOR (1002,1) through libgf_hal's 64-byte envelope.
 * 0249 (milestone 1b, after 0248's PRE_DETECT answered SPI_TRANSFER_ERROR): libgf_hal's init
 * order (HalContext::init): WAKEUP(1002,9) with reset-before-wakeup, a hardware reset pulse,
 * WAKEUP, then PRE_DETECT / DETECT_SENSOR retried only on FAILED_AND_RETRY; a clean TA restart;
 * read-only logs of the SPI pins, the reset pin and the QUP SE5 clocks.
 * 0250: the QSEE log buffer (TZ_OS_REGISTER_LOG_BUFFER, 32 KB in the pool) registered once and
 * its new lines logged ("TZ <cmd>|") after APP_START and every command; the app is "fingerprint"
 * to TZ (goodixfp.b03 metadata n=fingerprint; goodixfp is only the file name); power: 20 ms
 * after gpio65 (op 6: 100 ms, and 120 ms after each reset); gpio104 is pulsed after power-up and
 * after WAKEUP(reset) only; op 7 reads L9 back from the PMIC (SPMI observer, read only).
 * 0251: 0250 stalled the whole kernel log right after APP_START, in the first read of the log
 * buffer (or its IOLog). The buffer is no longer registered by default and never read on the
 * command path: op 8 registers it, op 9 reads its header byte by byte (each logged) and copies
 * it in 4 KB steps into a kernel copy that kern.sweet_qsee_log hands to user space as is.
 * 0253 (milestone 2): listener 10, the QSEE file service, registered with its own buffer in the
 * pool and served from a RAM store that user space fills (kern.sweet_qsee_file, "name\0bytes";
 * kern.sweet_qsee_files lists it); the TA's writes stay in RAM. Op 10 = init (the milestone,
 * SENSOR_INIT, ALGO_INIT, AUTH_INIT_FINISHED, SET_ACTIVE_GROUP 0), op 11 = one capture
 * (AUTHENTICATE, CAPTURE_IMG, ALGO_AUTHENTICATE, ALGO_KPI, AUTH_CANCEL), op 12 = cancel + off.
 * 0254: the TA opened every file and closed it at once: its libc's lseek(fd, 0, SEEK_END) failed
 * before any request reached us (fts_open: open, lseek, close), with the fd 100 we handed out.
 * The fs_msg replies match minkipc's layouts (checked again); fds are now small (8..23) like a
 * Linux qseecomd's. The first request of each kind is dumped (32 bytes), and an open closed with
 * nothing in between is pointed out. Op 11 follows FingerprintCore::onAuthDownEvt: AUTHENTICATE,
 * WAKEUP, SET_EXPO (level 1; op 13: 5), CAPTURE_IMG, ALGO_AUTHENTICATE with the HAL's fields,
 * the returned struct logged, ALGO_KPI, AUTH_CANCEL. ALGO_INIT +0x24 is logged as the SPMT flag.
 * 0255: listener 10 only probes existence (open + close); the contents go through
 * qsee_fts_read_file, i.e. the GP file service, listener 0x7000 (minkipc gpfs_msg.h). Op 10 now
 * registers it too (its own 0x7e000-byte buffer) and serves its reads from the same RAM store
 * (writes, removes, renames: RAM overlay, logged). Every other listener id TZ asks for is logged.
 * 0257: this TZ numbers the GP file commands from 0 (0 read, 1 write, 2 remove, 3 rename, as
 * DATA_FILE_* used to be); the first three requests of each command id are dumped raw. Enroll
 * and auth without an Android HAT (the factory "untrusted" mode, SZProductTest): op 14 enroll
 * begin (UNTRUSTED_CFG 1, PRE_ENROLL, ENROLL), op 15 one touch (WAKEUP, SET_EXPO, CAPTURE_IMG
 * op 1, ALGO_ENROLL, KPI; kern.sweet_qsee then reads the samples remaining, or -gf error), op 16
 * finish (SAVE_TEMPLATES, POST_ENROLL: the template lands in the RAM store), op 17 untrusted
 * auth (UNTRUSTED_CFG 0 + op 11's sequence; kern.sweet_qsee then reads the matched finger id,
 * or -gf error).
 * 0258: op 18 = untrusted auth as the HAL's retry loop (the returned auth struct fed back, retry
 * index in +0x1c, up to SENSOR_INIT's +0x40 retries, while the TA answers NOT_MATCH or
 * PREPROCESS_FAILED with +0x9c bit 0 set); kern.sweet_qsee_filesel + kern.sweet_qsee_fileout
 * hand a store file back to user space (templates kept across boots by user space, not persist).
 * 0259: op 19 = ENUMERATE + GET_ID (also at the end of op 10 and op 16, as the HAL does); op 20 =
 * op 18 driven by kern.sweet_qsee_arg (bits 0-3 auth type, 4 no UNTRUSTED_CFG 0, 5 UNTRUSTED_CFG
 * 1 first, 6 exposure 5, 7 no AUTHENTICATE).
 * 0260: the panel's own illumination of the spot (n7_38_0c_0a, Lunaris dtbo): op 22 local HBM on
 * (1000-nit white circle), 23 local HBM off (back to normal), 24 global HBM on, 25 global HBM off,
 * through SweetFramebuffer's DSI command path; kern.sweet_qsee_arg bit 8 (0x100) makes ops 15
 * and 20 light the spot first (3 frames), and turn it off at the end.
 * 0261: op 26 = lit auth while the finger is on the spot (kern.sweet_fod_press, sweet_touch.c):
 * until a match, the finger lifted (> 150 ms) or 3 s; at most 5 failed attempts until the next
 * good passcode. op 27 = unlock by the last match (< 3 s old) through SweetKeyStore. Both log one
 * summary line per attempt (quiet: no per-command lines).
 * A listener request from TrustZone (INCOMPLETE / BLOCKED_ON_LISTENER) is logged and answered
 * with a failure: no listener is registered and nothing is ever written anywhere (persist holds
 * the sensor's factory calibration).
 *
 * Only with boot-arg qsee=1, and only when asked: sysctl kern.sweet_qsee (bsd/dev/sweet_qsee_ctl.c)
 *   1 the milestone with a clean TA restart (goodixfp shut down if loaded, started again),
 *   2 the sensor's GPIOs off, 3 APP_SHUTDOWN goodixfp (if it is loaded), 4 goodixfp shutdown +
 *   start only (no sensor commands), 5 the milestone reusing a loaded goodixfp, 6 as 1 with slow
 *   power timings (100 ms settle, 120 ms after reset), 7 L9's PMIC registers (read only),
 *   8 register the QSEE log buffer (only), 9 copy it for kern.sweet_qsee_log (stalls: never),
 *   10 init with the file listener, 11 one capture, 12 cancel and sensor off, 13 = 11 at
 *   exposure level 5, 14 enroll begin, 15 one enroll touch, 16 enroll finish, 17 untrusted auth,
 *   18 untrusted auth with retries, 19 enumerate + authenticator id, 20 = 18 with kern.sweet_qsee_arg,
 *   22/23 local HBM on/off, 24/25 global HBM on/off, 26 auth while pressed, 27 unlock by the match.
 * Reading it gives the result of the last request (0 ok, else an errno).
 *
 * Memory: TrustZone reads what it is given by physical address, below 4 GB, physically
 * contiguous, and (no SHM bridge: SHM_BRIDGE_ENABLE is never called) as plain non-secure RAM.
 * Kernel RAM is above 4 GB (mkadt.py --highmem), so a contiguous allocation below 4 GB cannot
 * succeed (0233); the modem pool (0xE0000000, 16 MB) is nearly full. This takes its own 16 MB of
 * the same unmanaged low-bank hole: modem pool 0xE0000000, GPU 0xE1000000 (+5 MB), framebuffer
 * 0xE2000000 (+48 MB, to 0xE5000000), this 0xE8000000-0xE9000000, below 0xF0000000 like the
 * others. Mapped write-combined (Normal NC): TrustZone sees every write after a dsb.
 */
#define SWEET 1

#if defined(SWEET)
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/param.h>
#include <libkern/crc.h>

extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

extern IOMemoryDescriptor * MiniIOLowMemory(vm_size_t bytes, IOOptionBits cache, uint64_t * phys, void ** kernel);        /* MiniIOSurface.cpp */

/* TopazModem.cpp */
extern "C" int64_t topaz_fw_file_size(const char *path);
extern "C" int topaz_fw_file_read(const char *path, uint64_t off, void *dst, uint64_t n);
extern "C" const char *topaz_fw_phone(void);
extern "C" int topaz_rpm_ldo(uint32_t id, uint32_t uv, uint32_t ma, uint32_t set);
extern "C" int topaz_rpm_vote(uint32_t set, uint32_t type, uint32_t id, uint32_t key, uint32_t value);

static bool q_quiet;                            /* 0261: ops 26/27: only their summary lines */
#define LOG(fmt, ...)       do { if (!q_quiet) IOLog("qsee: " fmt "\n", ##__VA_ARGS__); } while (0)
#define LOGA(fmt, ...)      IOLog("qsee: " fmt "\n", ##__VA_ARGS__)

static uint64_t q_pool_pa;                      /* below 4 GB, in one piece, off the loader's lowdma= (MiniIOSurface.cpp) */
#define QSEE_POOL_PA        q_pool_pa
#define QSEE_POOL_SIZE      0x01000000ull
#define OFF_IMG             0x000000u           /* the TA image, 12 MB */
#define IMG_MAX             0xC00000u
#define OFF_CMD             0xC00000u           /* the gf_cmd buffer (libgf_hal: 2 MB dmabuf) */
#define CMD_SIZE            0x200000u
#define OFF_SB              0xE00000u           /* the 64-byte envelope (libgf_hal: the 4 KB sb) */
#define OFF_NAME            0xE01000u           /* APP_LOOKUP's name */
#define OFF_EXT             0xE02000u           /* SMC arguments past the fourth */
#define OFF_SGL             0xE03000u           /* the whitelist table */
#define OFF_LOG             0xE04000u           /* 0250: the QSEE log buffer, 32 KB */
#define LOG_SIZE            0x8000u
#define FN_REG_LOG_BUF      0x72000106u         /* TZ_OS_REGISTER_LOG_BUFFER_ID, arginfo 0x22 (PA, len) */
#define TA_NAME             "fingerprint"       /* what TZ calls goodixfp (b03 metadata) */
#define OFF_LSB             0xE10000u           /* 0253: listener 10's buffer (past the log area, 0xE04000-0xE0C000) */
#define LSB_SIZE            0x5000u             /* 20480 >= the 20040 bytes minkipc requires */
#define FN_REG_LISTENER     0x72000206u         /* TZ_OS_REGISTER_LISTENER_SMCINVOKE_ID, arginfo 0x83 */
#define FN_REG_LISTENER_OLD 0x72000201u         /* TZ_OS_REGISTER_LISTENER_ID */
#define FS_LISTENER         10u
#define FS_MAX_DATA         20000u
#define OFF_GSB             0xE30000u           /* 0255: listener 0x7000's buffer, to 0xEAE000 (pool: 0x1000000) */
#define GSB_SIZE            0x7e000u            /* GPFILE_SERVICE_BUF_LEN */
#define GPFS_LISTENER       0x7000u
#define QF_MAX_FILES        8
#define QF_FILE_MAX         (5u << 20)
#define QF_TOTAL_MAX        (12u << 20)
#define QF_NFD              16
#define QF_FD_BASE          8                   /* 0254: small fds, as a Linux qseecomd hands out (100 was refused) */

/* SMC function ids: SMC64 standard calls; owner 2 SIP, 50 QSEE OS, 48 TZ apps */
#define FN_FEAT_VERSION     0x42000603u
#define FN_APP_START        0x72000101u
#define FN_APP_SHUTDOWN     0x72000102u
#define FN_APP_LOOKUP       0x72000103u
#define FN_LISTENER_RSP     0x72000203u
#define FN_CONTINUE_LEGACY  0x72000204u
#define FN_CONTINUE_SMCINV  0x72000207u
#define FN_SEND_DATA        0x70000001u
#define FN_SEND_DATA_WL     0x70000006u
#define FN_WAITQ_ACK        0x42002401u
#define FN_WAITQ_RESUME     0x42002402u

#define SCM_INTERRUPTED     1
#define SCM_WAITQ_SLEEP     2
#define SCM_WAITQ_WAKE      3
#define SCM_EBUSY           (-12)
#define QSEE_APP_BUSY       (-315)

#define RES_SUCCESS         0u
#define RES_INCOMPLETE      1u
#define RES_BLOCKED         2u
#define RES_FAILURE         0xFFFFFFFFu
#define RESP_APP_ID         0xEE01u
#define RESP_LISTENER_ID    0xEE02u

/* the sensor (fingerprint-hw.md): vfp PM6125 L9 (RPM "ldoa" 9, 1.8 V), power gpio65, reset gpio104, irq gpio83 */
#define FP_LDO              9
#define FP_LDO_UV           1800000
#define FP_LDO_MA           100
#define GPIO_PWR            65
#define GPIO_RST            104
#define GPIO_IRQ            83
#define TLMM_CTL_OE         (1u << 9)           /* + function 0 (GPIO), 2 mA, no pull */
#define TLMM_IO_OUT         (1u << 1)
#define TLMM_EGPIO_PRESENT  (1u << 11)          /* the pin can belong to the LPASS island (read only) */
#define TLMM_EGPIO_ENABLE   (1u << 12)          /* ...but APPS owns it: pinmux function gpio sets it */

/* goodix targets / commands (libgf_hal tables) */
#define GF_TARGET_SENSOR    1002
#define GF_SENSOR_PRE_DETECT 0
#define GF_SENSOR_DETECT    1
#define GF_SENSOR_WAKEUP    9
#define GF_FAILED_AND_RETRY 0x458

/*
 * 0249, read-only diagnostics: GCC (0x1400000) QUPv3 wrapper 0 branches (gcc-khaje.c, the same
 * layout sweet_i2c1.c / sweet_touch.c use for SE1 0x1f274 and SE2 0x1f3a4: SE n's CBCR at
 * 0x1f144 + n * 0x130, its RCG right after it; bit 31 of a CBCR = clock off), the APCS vote
 * register 0x7900c (bits 6 m_ahb, 7 s_ahb, 8 core, 9 core_2x, 10 + n SE n). SE5 is presumed to
 * be the sensor's SPI (fingerprint-hw.md), on gpio14..17.
 */
#define GCC_PA              0x01400000ull
#define GCC_QUP_VOTE        0x7900cu
#define GCC_WRAP0_M_AHB     0x1f004u
#define GCC_WRAP0_S_AHB     0x1f008u
#define GCC_WRAP0_CORE      0x1f00cu
#define GCC_WRAP0_CORE2X    0x1f014u
#define GCC_WRAP0_S5_CBCR   (0x1f144u + 5 * 0x130u)

/* libgf_hal's err_table (0x53a20), 1000..1177 */
static const struct { uint32_t code; const char *name; } gf_errors[] = {
	{ 0, "OK" },
	{ 1000, "BASE" },
	{ 1001, "OUT_OF_MEMORY" },
	{ 1002, "OPEN_TA_FAILED" },
	{ 1003, "MODULE_NOT_INITED" },
	{ 1004, "BAD_PARAMS" },
	{ 1005, "NO_SPACE" },
	{ 1006, "MEMORY_COPY_FAILED" },
	{ 1007, "REACH_FINGERS_UPLIMIT" },
	{ 1008, "NOT_MATCH" },
	{ 1009, "CANCELED" },
	{ 1010, "TIMEOUT" },
	{ 1011, "PREPROCESS_FAILED" },
	{ 1012, "GENERIC" },
	{ 1013, "ACQUIRED_PARTIAL" },
	{ 1014, "ACQUIRED_IMAGER_DIRTY" },
	{ 1015, "DUPLICATE_FINGER" },
	{ 1016, "OPEN_DEVICE_FAILED" },
	{ 1017, "HAL_GENERAL_ERROR" },
	{ 1018, "HAL_FILE_DESCRIPTION_NULL" },
	{ 1019, "HAL_IOCTL_FAILED" },
	{ 1020, "HAL_TIMER_FUNC" },
	{ 1021, "CORRUPT_CONTENT" },
	{ 1022, "INCORRECT_VERSION" },
	{ 1023, "CORRUPT_OBJECT" },
	{ 1024, "INVALID_DATA" },
	{ 1025, "SPI_TRANSFER_ERROR" },
	{ 1026, "SPI_GENERAL_ERROR" },
	{ 1027, "SPI_IRQ_HANDLE" },
	{ 1028, "SPI_RAW_DATA_CRC_FAILED" },
	{ 1029, "SPI_RAW_DATA_BUF_BUSY" },
	{ 1030, "SPI_FW_CFG_DATA_ERROR" },
	{ 1031, "SPI_FW_DOWNLOAD_FAILED" },
	{ 1032, "SPI_CFG_DOWNLOAD_FAILED" },
	{ 1033, "SAVE_FP_TEMPLATE" },
	{ 1034, "FP_BUSY" },
	{ 1035, "OPEN_SECURE_OBJECT_FAILED" },
	{ 1036, "READ_SECURE_OBJECT_FAILED" },
	{ 1037, "WRITE_SECURE_OBJECT_FAILED" },
	{ 1038, "DELETE_SECURE_OBJECT_FAILED" },
	{ 1039, "SECURE_OBJECT_NOT_EXIST" },
	{ 1040, "WRITE_CONFIG_FAILED" },
	{ 1041, "TEST_SENSOR_FAILED" },
	{ 1042, "SET_MODE_FAILED" },
	{ 1043, "CHIP_ID_NOT_CORRECT" },
	{ 1044, "MAX_NUM" },
	{ 1045, "TEST_BAD_POINT_FAILED" },
	{ 1046, "TEST_FRR_FAR_ENROLL_DIFFERENT_FINGER" },
	{ 1047, "DUPLICATE_AREA" },
	{ 1048, "SPI_COMMUNICATION" },
	{ 1049, "FINGER_NOT_EXIST" },
	{ 1050, "INVALID_PREPROCESS_VERSION" },
	{ 1051, "TA_DEAD" },
	{ 1052, "NAV_TOO_FAST" },
	{ 1053, "UNSUPPORT_CHIP" },
	{ 1054, "INVALID_FINGER_PRESS" },
	{ 1055, "TA_GENERATE_RANDOM" },
	{ 1056, "BIO_ASSAY_FAIL" },
	{ 1057, "INVALID_HAT_VERSION" },
	{ 1058, "INVALID_CHALLENGE" },
	{ 1059, "UNTRUSTED_ENROLL" },
	{ 1060, "INVALID_BASE" },
	{ 1061, "SENSOR_BROKEN_CHECK_NEXT_FRAME" },
	{ 1062, "SENSOR_BROKEN_CHECK_ALGO_ERROR" },
	{ 1063, "SENSOR_IS_BROKEN" },
	{ 1064, "SENSOR_NOT_AVAILABLE" },
	{ 1065, "SENSOR_TEST_FAILED" },
	{ 1066, "MATCH_FAIL_AND_RETRY" },
	{ 1067, "FINGER_NOT_LEAVE" },
	{ 1068, "GET_TEMPERATURE_FAILED" },
	{ 1069, "GET_OTP_INFO_FAILED" },
	{ 1070, "TEST_RESET_PIN" },
	{ 1071, "TEST_INTERRUPT_PIN" },
	{ 1072, "UNKNOWN_CMD" },
	{ 1073, "TEST_SPI_TRANSFER_TIMEOUT" },
	{ 1074, "ENCODE_TLV" },
	{ 1075, "INVALID_FP_ID" },
	{ 1076, "NATIVE_SERVICE_BASE" },
	{ 1077, "NATIVE_SERVICE_GETSERVICE" },
	{ 1078, "NATIVE_SERVICE_INIT_HAL" },
	{ 1079, "MKDIR_FAILED" },
	{ 1080, "FILE_OPEN_FAILED" },
	{ 1081, "FILE_NOT_EXIST" },
	{ 1082, "FILE_READ_FAILED" },
	{ 1083, "FILE_WRITE_FAILED" },
	{ 1084, "FILE_DELETE_FAILED" },
	{ 1085, "TOO_MUCH_UNDER_SATURATED_PIXELS" },
	{ 1086, "TOO_MUCH_OVER_SATURATED_PIXELS" },
	{ 1087, "SENSOR_HAS_CHANGED" },
	{ 1088, "OPEN_SESSION_FAILED" },
	{ 1089, "FACTORY_TEST_FAILED" },
	{ 1090, "NO_GROUP_ID" },
	{ 1091, "UNKNOWN_TEST_TOKEN" },
	{ 1092, "FINGER_FEATURE_STUDY_FAILED" },
	{ 1093, "INVALID_OTP_VERSION" },
	{ 1094, "CALIBRATION_NOT_READY" },
	{ 1095, "ALGO_INVALID_DATA" },
	{ 1096, "TOO_FAST" },
	{ 1097, "TEST_NOT_SUPPORTED" },
	{ 1098, "NO_NEED_UPDATE_BASE" },
	{ 1099, "OTP_CHECK_FAIL" },
	{ 1100, "INIT_ALGO_REGISTER_INFO" },
	{ 1101, "DYNAMIC_ENROLL_INVALID_PRESS_TOO_MUCH" },
	{ 1102, "DYNAMIC_ERNOLL_INCOMPLETE_TEMPLATE" },
	{ 1103, "ALGO_DIRTY_FINGER" },
	{ 1104, "PREPROCESS_FAIL_AND_RETRY" },
	{ 1105, "CRC_CHECK_FAILED_AND_RETRY" },
	{ 1106, "ALGO_COVER_BROKEN" },
	{ 1108, "FARGO_CHIP_ID_NOT_CORRECT" },
	{ 1109, "CREATE_FINGER_TEMPLATE" },
	{ 1110, "DUMP_CONFIG_NOT_CORRECT" },
	{ 1111, "INVALID_STATE" },
	{ 1112, "FAILED_AND_RETRY" },
	{ 1113, "MT_INFO_CHECK_FAIL" },
	{ 1114, "TEST_RESET_INT_PIN_MCU" },
	{ 1115, "TEST_RESET_INT_PIN_SENSOR" },
	{ 1116, "TEST_RESET_INT_PIN_PMIC" },
	{ 1117, "TEST_MT" },
	{ 1118, "TEST_SPMT" },
	{ 1119, "TEST_OTP" },
	{ 1120, "CHIP_IS_NOT_READY" },
	{ 1121, "FACTORY_FOV_INVALID" },
	{ 1122, "FACTORY_BADPOINT_INVALID" },
	{ 1123, "FACTORY_SCALE_INVALID" },
	{ 1124, "FACTORY_TNOISE_INVALID" },
	{ 1125, "FACTORY_SNOISE_INVALID" },
	{ 1126, "FACTORY_FLESH_TOUCHDIFF_INVALID" },
	{ 1127, "FACTORY_LIGHT_LEAK_RATIO_INVALID" },
	{ 1128, "FACTORY_RELATIVEILLUMINANCE_INVALID" },
	{ 1129, "FACTORY_CROP_INVALID" },
	{ 1130, "FACTORY_SSNR_INVALID" },
	{ 1131, "FACTORY_SHAPENESS_INVALID" },
	{ 1132, "FACTORY_CONSTRAST_INVALID" },
	{ 1133, "FACTORY_RAWDATA_INVALID" },
	{ 1134, "HOLD_MCU_FAILED" },
	{ 1135, "CAPTURE_IMAGE_FAILED" },
	{ 1136, "NO_NEED_FORCE_STUDY" },
	{ 1137, "NOT_LIVE_FINGER" },
	{ 1138, "RESIDUAL_FINGER" },
	{ 1139, "FACTORY_SCREEN_STRUCT_INVALID" },
	{ 1140, "ALGO_INIT_FAILED" },
	{ 1141, "NOT_MATCH_NOT_LIVE_FINGER" },
	{ 1142, "ENROLL_AUTH_TOKEN_TIME_OUT" },
	{ 1143, "UI_READY_TIMEOUT" },
	{ 1144, "FACTORY_TILT_LEVEL_INVALID" },
	{ 1145, "ALG_ANTIPEEPING_FINGER" },
	{ 1146, "ALG_SCREEN_STRUCT_IMG" },
	{ 1147, "ACQUIRED_IMAGER_DRY" },
	{ 1148, "ACQUIRED_IMAGER_WET" },
	{ 1149, "FACTORY_CAHRT_DIRECTION_INVALID" },
	{ 1150, "GPIO_FAILED" },
	{ 1151, "DSP_NOT_AVAILABLE" },
	{ 1152, "DSP_WAIT_TIMEOUT" },
	{ 1153, "DSP_GET_FEATURE_FAIL" },
	{ 1155, "UI_DISAPPEAR" },
	{ 1156, "FARR_MOCK_DISABLE" },
	{ 1157, "ACQUIRED_NOT_LIVE_FINGER" },
	{ 1158, "RPMB_GENERAL_ERROR" },
	{ 1159, "RPMB_WRITE_ERROR" },
	{ 1160, "RPMB_READ_ERROR" },
	{ 1161, "CHECK_PERFORMANCE_TESTING_RESULT_NOT_PASS" },
	{ 1162, "ALG_LOGO_DETECTION_FAILED" },
	{ 1163, "BRIGHTNESS_CHANGE_FAIL" },
	{ 1164, "BRIGHTNESS_NOT_STABILITY" },
	{ 1165, "CHART_DIRECTION_INCORRECT" },
	{ 1166, "TEST_SMT" },
	{ 1167, "ANOMALY_FINGER" },
	{ 1168, "NEED_CANCLE_ENROLL" },
	{ 1170, "TA_TRANSFER_SIZE" },
	{ 1171, "TEMPORARY_LOCKOUT" },
	{ 1172, "PERMANENT_LOCKOUT" },
	{ 1173, "SLAVE_TA_DEAD" },
	{ 1174, "ACQUIRED_THICK_FILM" },
	{ 1175, "TYPE_NOT_SUPPORTED" },
	{ 1176, "MEMORY_OVERFLOW" },
	{ 1177, "FAST_DOWN" },
};

static const char *
gf_err_name(uint32_t code)
{
	for (unsigned i = 0; i < sizeof(gf_errors) / sizeof(gf_errors[0]); i++) {
		if (gf_errors[i].code == code) {
			return gf_errors[i].name;
		}
	}
	return "?";
}

static IOLock *q_lock;
static uint8_t *q_va;
static int q_last = -1;                         /* what reading the sysctl answers */
static uint64_t q_version;
static bool q_whitelist, q_powered;
static uint32_t q_goodix_id, q_seq;
static bool q_log_tried, q_log_ok;
static unsigned q_settle_ms = 20, q_reset_ms = 60;
static bool q_lsnr_ok;                          /* 0253: listener 10 registered */
static void fs_serve(void);
static bool q_gp_ok;                            /* 0255: listener 0x7000 registered */
static void gp_serve(void);

static int sweet_spmi_init(void) { return -1; }
static int sweet_spmi_read_any(__unused unsigned sid, __unused unsigned addr, __unused uint8_t *out) { return -1; }

static inline void mb(void) { __asm__ volatile ("dsb sy" ::: "memory"); }

static uint64_t
ms_since(uint64_t t0)
{
	uint64_t ns;
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	return ns / 1000000;
}

/* ---------------------------------------------------------------- the pool */

static bool
pool_map(void)
{
	if (q_va != NULL) {
		return true;
	}
	void * at = NULL;

	if (MiniIOLowMemory(QSEE_POOL_SIZE, kIOMapWriteCombineCache, &q_pool_pa, &at) == NULL || at == NULL) {
		LOG("pool: no 16 MB below 4 GB left of what the loader kept (lowdma=)");
		return false;
	}
	q_va = (uint8_t *)at;
	LOG("pool %llx-%llx mapped write-combined", QSEE_POOL_PA, QSEE_POOL_PA + QSEE_POOL_SIZE);
	return true;
}

/* ---------------------------------------------------------------- SCM */

static void
smc8(uint64_t a[8])
{
	register uint64_t x0 __asm__("x0") = a[0], x1 __asm__("x1") = a[1], x2 __asm__("x2") = a[2],
	    x3 __asm__("x3") = a[3], x4 __asm__("x4") = a[4], x5 __asm__("x5") = a[5], x6 __asm__("x6") = a[6],
	    x7 __asm__("x7") = a[7];
	__asm__ volatile ("smc #0"
            : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
            :
            : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
	a[0] = x0; a[1] = x1; a[2] = x2; a[3] = x3; a[4] = x4; a[5] = x5; a[6] = x6; a[7] = x7;
}

/*
 * One SCM call the way Linux's __scm_smc_call() makes it: x2..x5 the first four arguments, or with
 * more than four x2..x4 the first three and x5 the physical address of the rest (u64 each).
 * INTERRUPTED is resumed (x0 = 1, x6 the session), WAITQ sleep/wake answered, EBUSY and the
 * QSEE "app busy" result retried 20 times 30 ms apart. Returns x0 (0 ok, < 0 an SCM error, or
 * -1000 for a timeout); ret = x1..x3 = { result, resp_type, data }.
 */
static int64_t
scm_call(uint32_t fn, uint32_t arginfo, const uint64_t *args, unsigned n, uint64_t ret[3])
{
	uint64_t a[8];
	unsigned busy = 0, resumes = 0, waits = 0;
	const uint64_t t0 = mach_absolute_time();

	ret[0] = ret[1] = ret[2] = 0;
	for (;;) {
		bzero(a, sizeof(a));
		a[0] = fn;
		a[1] = arginfo;
		if (n <= 4) {
			for (unsigned i = 0; i < n; i++) {
				a[2 + i] = args[i];
			}
		} else {
			uint64_t *ext = (uint64_t *)(q_va + OFF_EXT);
			bzero(ext, 7 * sizeof(uint64_t));
			for (unsigned i = 0; i < 3; i++) {
				a[2 + i] = args[i];
			}
			for (unsigned i = 3; i < n && i < 10; i++) {
				ext[i - 3] = args[i];
			}
			mb();
			a[5] = QSEE_POOL_PA + OFF_EXT;
		}
		const uint64_t orig[6] = { a[0], a[1], a[2], a[3], a[4], a[5] };
		smc8(a);
		while ((a[0] == SCM_INTERRUPTED || a[0] == SCM_WAITQ_SLEEP || a[0] == SCM_WAITQ_WAKE) &&
		    ms_since(t0) < 30000) {
			if (a[0] == SCM_INTERRUPTED) {
				uint64_t s = a[6];
				resumes++;
				bzero(a, sizeof(a));
				a[0] = SCM_INTERRUPTED;
				for (unsigned i = 1; i < 6; i++) {
					a[i] = orig[i];
				}
				a[6] = s;
			} else {
				/* x1 wq_ctx, x2 smc_call_ctx: nobody else waits here, so resume (or ack) at once */
				uint64_t ctx = a[2];
				bool sleep = a[0] == SCM_WAITQ_SLEEP;
				if (waits++ < 4) {
					LOG("  scm %08x: WAITQ %s (wq %llu, ctx %llu)", fn, sleep ? "sleep" : "wake", a[1], ctx);
				}
				if (sleep) {
					IOSleep(1);
				}
				bzero(a, sizeof(a));
				a[0] = sleep ? FN_WAITQ_RESUME : FN_WAITQ_ACK;
				a[1] = 1;
				a[2] = ctx;
			}
			smc8(a);
		}
		if (a[0] == SCM_INTERRUPTED || a[0] == SCM_WAITQ_SLEEP || a[0] == SCM_WAITQ_WAKE) {
			LOG("  scm %08x: still x0=%lld after 30 s (%u resumes, %u waits): given up", fn, (int64_t)a[0], resumes, waits);
			return -1000;
		}
		if (((int64_t)a[0] == SCM_EBUSY || (a[0] == 0 && (int32_t)a[1] == QSEE_APP_BUSY)) && busy < 20) {
			busy++;
			IOSleep(30);
			continue;
		}
		break;
	}
	ret[0] = a[1];
	ret[1] = a[2];
	ret[2] = a[3];
	if (resumes > 0 || busy > 0) {
		LOG("  scm %08x: %u resumes, %u busy retries, %llu ms", fn, resumes, busy, ms_since(t0));
	}
	return (int64_t)a[0];
}

static const char *
result_name(uint32_t r)
{
	return r == RES_SUCCESS ? "SUCCESS" : r == RES_INCOMPLETE ? "INCOMPLETE" : r == RES_BLOCKED ? "BLOCKED_ON_LISTENER" :
	       r == 3 ? "CBACK_REQUEST" : r == RES_FAILURE ? "FAILURE" : "?";
}

/*
 * After a QSEOS call: TrustZone may want a listener (file system 10, time 11, RPMB 0x2000...).
 * Listener 10 (0253) is served from the RAM store and answered SUCCESS (its own result is in the
 * message); any other one is answered "failure" (LISTENER_RSP status -1); a blocked session is
 * told to continue. At most 2000 rounds (big files come in 20000-byte reads). True on SUCCESS.
 */
static bool
qsee_finish(const char *what, int64_t x0, uint64_t ret[3], uint32_t app_id)
{
	unsigned served = 0;
	for (unsigned round = 0; round < 2000; round++) {
		uint32_t res = (uint32_t)ret[0], type = (uint32_t)ret[1], data = (uint32_t)ret[2];
		if (x0 != 0) {
			LOG("%s: SCM error %lld (x1 %llx x2 %llx x3 %llx)", what, x0, ret[0], ret[1], ret[2]);
			return false;
		}
		if (res == RES_INCOMPLETE && data == FS_LISTENER && q_lsnr_ok) {
			fs_serve();
			served++;
			uint64_t a[2] = { FS_LISTENER, RES_SUCCESS };
			x0 = scm_call(FN_LISTENER_RSP, 0x2, a, 2, ret);
			continue;
		}
		if (res == RES_INCOMPLETE && data == GPFS_LISTENER && q_gp_ok) {
			gp_serve();
			served++;
			uint64_t a[2] = { GPFS_LISTENER, RES_SUCCESS };
			x0 = scm_call(FN_LISTENER_RSP, 0x2, a, 2, ret);
			continue;
		}
		LOG("%s: result %d %s, resp_type %x, data %u (0x%x)%s", what, (int32_t)res, result_name(res), type, data, data,
		    served > 0 ? " (after file requests)" : "");
		if (res == RES_SUCCESS) {
			if (served > 0) {
				LOG("%s: %u file requests served", what, served);
			}
			return true;
		}
		if (res == RES_INCOMPLETE) {
			/* not registered here: TZ has no buffer of ours for it, so there is no request to show */
			LOG("%s: TrustZone asks listener %u (0x%x)%s, not registered here (no request buffer to show): answered FAILURE",
			    what, data, data, data == 10 ? " = file system" : data == 11 ? " = time" : data == 0x2000 ? " = RPMB" :
			    data == 0x7000 ? " = GP fs" : data == 0x3000 ? " = SSD" : data == 0x2001 ? " = GPT" : "");
			uint64_t a[2] = { data, RES_FAILURE };
			x0 = scm_call(FN_LISTENER_RSP, 0x2, a, 2, ret);
			continue;
		}
		if (res == RES_BLOCKED) {
			LOG("%s: blocked on listener %u (session %u): CONTINUE_BLOCKED", what, data, type);
			uint64_t a[1] = { type };
			x0 = scm_call(FN_CONTINUE_SMCINV, 0x1, a, 1, ret);
			if (x0 != 0) {
				LOG("%s: CONTINUE_BLOCKED (smcinvoke) x0 %lld: the legacy one with app %u", what, x0, app_id);
				a[0] = app_id;
				x0 = scm_call(FN_CONTINUE_LEGACY, 0x1, a, 1, ret);
			}
			continue;
		}
		return false;
	}
	LOG("%s: still not done after 2000 listener rounds: given up", what);
	return false;
}

/* SIP feature version (Linux: qseecom_init_control, qseecom_check_whitelist_feature) */
static bool
qsee_feature(uint32_t feature, uint64_t *version)
{
	uint64_t a[1] = { feature }, ret[3];
	int64_t x0 = scm_call(FN_FEAT_VERSION, 0x1, a, 1, ret);
	*version = ret[0];
	LOG("feature %u: x0 %lld, version %llx (%llu.%llu.%llu)", feature, x0, ret[0], (ret[0] >> 22) & 0x3ff,
	    (ret[0] >> 12) & 0x3ff, ret[0] & 0xfff);
	return x0 == 0;
}

/* APP_LOOKUP: the app id, 0 when the app is not loaded, -1 on an error */
static int64_t
qsee_lookup(const char *name)
{
	char *buf = (char *)(q_va + OFF_NAME);
	uint64_t ret[3];

	bzero(buf, 0x1000);
	strlcpy(buf, name, 0x100);
	mb();
	uint64_t a[2] = { QSEE_POOL_PA + OFF_NAME, strlen(name) };
	int64_t x0 = scm_call(FN_APP_LOOKUP, 0x22, a, 2, ret);
	if (x0 != 0) {
		LOG("lookup %s: SCM error %lld", name, x0);
		return -1;
	}
	if ((uint32_t)ret[0] == RES_FAILURE) {
		LOG("lookup %s: not loaded (result FAILURE)", name);
		return 0;
	}
	if ((uint32_t)ret[0] == RES_SUCCESS && (uint32_t)ret[1] == RESP_APP_ID) {
		LOG("lookup %s: app id %u", name, (uint32_t)ret[2]);
		return (uint32_t)ret[2];
	}
	LOG("lookup %s: unexpected result %d resp_type %x data %u", name, (int32_t)ret[0], (uint32_t)ret[1], (uint32_t)ret[2]);
	return -1;
}

/* ---------------------------------------------------------------- the sensor's power */

static volatile uint32_t *
tlmm(unsigned gpio)
{
	/* the TLMM tile of each GPIO (pinctrl-sm6115.c, as TopazModem's tlmm_tile): S 0x900000, E 0xd00000, W 0x500000 */
	static const char tile[] = "WWWWWWWWEEEEWWWWWWEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEWWWWWWWSSSSSSSSWWWWWWWEEWEEWWWWWWSSSSSSSSSSSSSSS";
	if (gpio >= sizeof(tile) - 1) {
		return NULL;
	}
	uint64_t base = tile[gpio] == 'S' ? 0x00900000ull : tile[gpio] == 'E' ? 0x00D00000ull : 0x00500000ull;
	return (volatile uint32_t *)ml_io_map(base + gpio * 0x1000ull, 0x1000);
}

static bool
gpio_out(unsigned gpio, bool high)
{
	volatile uint32_t *g = tlmm(gpio);
	if (g == NULL) {
		LOG("gpio%u: no mapping", gpio);
		return false;
	}
	uint32_t ctl0 = g[0], io0 = g[1];
	/* keep APPS the owner of an eGPIO (0x1a00 as Android's pinctrl leaves it), or the IO writes go nowhere */
	uint32_t ctl = (ctl0 & ~0x3ffu) | TLMM_CTL_OE;
	if (ctl0 & TLMM_EGPIO_PRESENT) {
		ctl |= TLMM_EGPIO_ENABLE;
	}
	g[1] = high ? TLMM_IO_OUT : 0;              /* the level first, then the output enable */
	mb();
	g[0] = ctl;
	mb();
	LOG("gpio%u: ctl %08x io %08x -> ctl %08x io %08x (%s)", gpio, ctl0, io0, g[0], g[1], high ? "high" : "low");
	return true;
}

/* read only: the presumed SPI pins, the reset pin, and the QUP clocks */
static void
fp_diag(const char *when)
{
	/* not gpio14..17 or the QUP clocks: TZ owns the sensor's SPI and touching them hangs the phone */
	static const unsigned pins[] = { GPIO_RST, GPIO_IRQ };
	for (unsigned i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) {
		volatile uint32_t *g = tlmm(pins[i]);
		if (g != NULL) {
			uint32_t ctl = g[0], io = g[1];
			LOG("diag %s: gpio%u ctl %08x (func %u, drv %u mA, pull %u, oe %u) io %08x", when, pins[i], ctl,
			    (ctl >> 2) & 0xf, (((ctl >> 6) & 7) + 1) * 2, ctl & 3, (ctl >> 9) & 1, io);
		}
	}
}

/* FP_IOC_RESET / fp_hw_reset(): reset low, 5 ms, high, then delay_ms */
static bool
fp_reset_pulse(unsigned delay_ms)
{
	if (!gpio_out(GPIO_RST, false)) {
		return false;
	}
	IOSleep(5);
	if (!gpio_out(GPIO_RST, true)) {
		return false;
	}
	IOSleep(delay_ms);
	return true;
}

static void
fp_power_off(void)
{
	LOG("sensor off (it was %s)", q_powered ? "powered by this" : "not powered by this");
	gpio_out(GPIO_RST, false);
	gpio_out(GPIO_PWR, false);
	q_powered = false;
	/* L9 also feeds BT vdd-io, the codec's vddpx/rxtx and a vddio: it stays on */
	LOG("sensor off: reset and power GPIOs low (L9 left on: shared with BT and the codec)");
}

/*
 * TrustZone asks the RPM for the CX rail while it drives the sensor's bus and lets go of it after; the boot loader's word for the rail
 * is gone by then, and with none of ours it falls under the graphics as they run: the phone resets. So ours first.
 */
extern "C" int darwin_rails_hold(uint32_t level);
extern "C" uint32_t darwin_cx_millivolts(void);

/*
 * And the buses: Linux's clk-smd-rpm.c asks for every one of the RPM's clocks at its most, awake and at rest, as it starts, so that none falls
 * when another of the chip's processors lets go of it (clk_smd_rpm_handoff). Boot-arg qsee_bus=0: not here.
 */
static void
buses_hold(void)
{
	static const struct { uint32_t type, id; const char *what; } clocks[] = {
		{ 0x326b6c63, 0, "memory" }, { 0x316b6c63, 0, "peripheral NoC" }, { 0x316b6c63, 1, "configuration NoC" },
		{ 0x316b6c63, 2, "system NoC" }, { 0x316b6c63, 5, "audio NoC" }, { 0x00707571, 0, "QUP" },
		{ 0x69786d6d, 0, "multimedia NoC" }, { 0x69786d6d, 1, "multimedia NoC, real time" },
	};
	static bool held;
	uint32_t want = 1;

	(void)PE_parse_boot_argn("qsee_bus", &want, sizeof(want));
	for (unsigned i = 0; !held && want != 0 && i < sizeof(clocks) / sizeof(clocks[0]); i++) {
		const int rest = topaz_rpm_vote(1, clocks[i].type, clocks[i].id, 0x007a484b, 0x7fffffff);
		const int awake = topaz_rpm_vote(0, clocks[i].type, clocks[i].id, 0x007a484b, 0x7fffffff);

		LOGA("bus held at its most: %s: %d, %d", clocks[i].what, awake, rest);
	}
	held = true;
}

static void
rails_hold(void)
{
	static bool held;
	uint32_t level = 0x180;         /* TURBO; boot-arg qsee_cx=LEVEL, 0: no vote */

	(void)PE_parse_boot_argn("qsee_cx", &level, sizeof(level));
	if (!held && level != 0) {
		const uint32_t was = darwin_cx_millivolts();
		const int r = darwin_rails_hold(level);

		IOSleep(20);
		LOGA("the CX and MX rails held at level %#x: %d; CX %u mV before, %u mV now", level, r, was, darwin_cx_millivolts());
		held = r == 0;
	}
}

static bool
fp_power_on(void)
{
	rails_hold();
	buses_hold();
	int act = topaz_rpm_ldo(FP_LDO, FP_LDO_UV, FP_LDO_MA, 0);
	LOG("sensor: RPM ldoa%u %u uV %u mA, active set: %d (0: taken)", FP_LDO, FP_LDO_UV, FP_LDO_MA, act);
	if (act != 0) {
		return false;
	}
	IOSleep(2);
	if (!gpio_out(GPIO_PWR, true)) {
		return false;
	}
	q_powered = true;
	IOSleep(q_settle_ms);
	/* HalContext::init: reset(true) = fp_hw_reset(60) */
	LOG("sensor: gpio65 high %u ms, reset pulse, then %u ms", q_settle_ms, q_reset_ms);
	if (!fp_reset_pulse(q_reset_ms)) {
		return false;
	}
	volatile uint32_t *irq = tlmm(GPIO_IRQ);
	if (irq != NULL) {
		LOG("sensor: on; irq gpio%u ctl %08x io %08x (level %u)", GPIO_IRQ, irq[0], irq[1], irq[1] & 1);
	}
	return true;
}

/* ---------------------------------------------------------------- the QSEE log */

/* once per boot (TZ keeps the buffer): the pool's 32 KB, zeroed */
static void
tz_log_register(void)
{
	uint64_t ret[3];

	if (q_log_tried) {
		return;
	}
	q_log_tried = true;
	bzero(q_va + OFF_LOG, LOG_SIZE);
	mb();
	uint64_t a[2] = { QSEE_POOL_PA + OFF_LOG, LOG_SIZE };
	int64_t x0 = scm_call(FN_REG_LOG_BUF, 0x22, a, 2, ret);
	q_log_ok = x0 == 0 && (uint32_t)ret[0] != RES_FAILURE;
	LOG("QSEE log buffer %llx (%u bytes): x0 %lld, result %d, resp_type %x, data %x: %s", QSEE_POOL_PA + OFF_LOG, LOG_SIZE,
	    x0, (int32_t)ret[0], (uint32_t)ret[1], (uint32_t)ret[2], q_log_ok ? "registered" : "NOT registered, no TZ log");
}

/*
 * op 9: the log buffer copied for kern.sweet_qsee_log. First the 8 header bytes one at a time,
 * each logged before the next read (if a read stalls, the last line says where), then the rest
 * in 4 KB memcpy steps, each logged. Nothing parses it here: user space does.
 */
static uint8_t *q_log_copy;
static uint32_t q_log_copy_len;

static int
tz_log_copy(void)
{
	if (!q_log_ok) {
		LOG("log copy: the buffer is not registered (op 8 first)");
		return ENOENT;
	}
	if (q_log_copy == NULL) {
		q_log_copy = (uint8_t *)IOMalloc(LOG_SIZE);
		if (q_log_copy == NULL) {
			return ENOMEM;
		}
	}
	q_log_copy_len = 0;
	const volatile uint8_t *b = q_va + OFF_LOG;
	mb();
	for (unsigned i = 0; i < 8; i++) {
		LOG("log copy: reading header byte %u", i);
		q_log_copy[i] = b[i];
		LOG("log copy: header byte %u = %02x", i, q_log_copy[i]);
	}
	for (uint32_t off = 8; off < LOG_SIZE; off += 0x1000) {
		uint32_t n = LOG_SIZE - off < 0x1000u ? LOG_SIZE - off : 0x1000u;
		memcpy(q_log_copy + off, (const void *)(q_va + OFF_LOG + off), n);
		LOG("log copy: %u bytes at +0x%x copied", n, off);
	}
	q_log_copy_len = LOG_SIZE;
	LOG("log copy: %u bytes ready in kern.sweet_qsee_log", q_log_copy_len);
	return 0;
}

/* kern.sweet_qsee_log (bsd/dev/sweet_qsee_ctl.c): the copy into dst, its length (0: none) */
extern "C" uint32_t
sweet_qsee_log_get(void *dst, uint32_t max)
{
	uint32_t n = 0;
	if (q_lock == NULL) {
		return 0;
	}
	IOLockLock(q_lock);
	if (q_log_copy != NULL) {
		n = q_log_copy_len < max ? q_log_copy_len : max;
		memcpy(dst, q_log_copy, n);
	}
	IOLockUnlock(q_lock);
	return n;
}

/* ---------------------------------------------------------------- the TA */

static const char *const ta_files[] = {
	"image/goodixfp.mdt", "image/goodixfp.b00", "image/goodixfp.b01", "image/goodixfp.b02", "image/goodixfp.b03",
	"image/goodixfp.b04", "image/goodixfp.b05", "image/goodixfp.b06", "image/goodixfp.b07",
};

/* goodixfp.mdt ‖ b00 ‖ ... ‖ b(e_phnum-1), back to back (qseecom.c __qseecom_get_fw_data) */
static bool
ta_image(uint32_t *mdt_len, uint32_t *img_len)
{
	uint8_t *img = q_va + OFF_IMG;
	uint64_t off = 0;
	const uint64_t t0 = mach_absolute_time();

	*mdt_len = *img_len = 0;
	int64_t sz = topaz_fw_file_size(ta_files[0]);
	LOG("TA: firmware table %s, %s %lld bytes", topaz_fw_phone(), ta_files[0], sz);
	if (sz <= 64 || sz > 0x10000) {
		LOG("TA: no usable %s (-2: the partition is not readable yet)", ta_files[0]);
		return false;
	}
	if (topaz_fw_file_read(ta_files[0], 0, img, (uint64_t)sz) != 0) {
		LOG("TA: reading %s failed", ta_files[0]);
		return false;
	}
	if (img[0] != 0x7f || img[1] != 'E' || img[2] != 'L' || img[3] != 'F' || img[4] != 2) {
		LOG("TA: %s is not ELF64 (%02x %02x %02x %02x class %u)", ta_files[0], img[0], img[1], img[2], img[3], img[4]);
		return false;
	}
	uint16_t phnum = *(uint16_t *)(img + 0x38);
	LOG("TA: mdt ELF64, %u program headers", phnum);
	if (phnum == 0 || phnum > sizeof(ta_files) / sizeof(ta_files[0]) - 1) {
		LOG("TA: %u segments, this knows b00..b07", phnum);
		return false;
	}
	*mdt_len = (uint32_t)sz;
	off = (uint64_t)sz;
	for (unsigned i = 1; i <= phnum; i++) {
		sz = topaz_fw_file_size(ta_files[i]);
		if (sz < 0 || off + (uint64_t)sz > IMG_MAX) {
			LOG("TA: %s: size %lld at %llu does not fit %u", ta_files[i], sz, off, IMG_MAX);
			return false;
		}
		if (sz > 0 && topaz_fw_file_read(ta_files[i], 0, img + off, (uint64_t)sz) != 0) {
			LOG("TA: reading %s failed", ta_files[i]);
			return false;
		}
		off += (uint64_t)sz;
	}
	mb();
	*img_len = (uint32_t)off;
	LOG("TA: image %u bytes (mdt %u) at %llx, read in %llu ms", *img_len, *mdt_len, QSEE_POOL_PA + OFF_IMG, ms_since(t0));
	return true;
}

static int64_t
ta_start(void)
{
	uint32_t mdt_len, img_len;
	uint64_t ret[3];

	if (!ta_image(&mdt_len, &img_len)) {
		return -1;
	}
	uint64_t a[3] = { mdt_len, img_len, QSEE_POOL_PA + OFF_IMG };
	const uint64_t t0 = mach_absolute_time();
	int64_t x0 = scm_call(FN_APP_START, 0x3, a, 3, ret);
	LOG("APP_START goodixfp: x0 %lld after %llu ms", x0, ms_since(t0));
	bool started = qsee_finish("APP_START goodixfp", x0, ret, 0);
	if (!started) {
		return -1;
	}
	if ((uint32_t)ret[1] != RESP_APP_ID || (uint32_t)ret[2] == 0) {
		LOG("APP_START goodixfp: no app id (resp_type %x data %u)", (uint32_t)ret[1], (uint32_t)ret[2]);
		return -1;
	}
	return (uint32_t)ret[2];
}

/*
 * One goodix command (CaEntry::sendCommand): the gf_cmd in the 2 MB buffer, the 64-byte envelope
 * at the start of the sb, SEND_DATA with request = response = the envelope. The 32-bit PA at
 * envelope +0 is what qseecom's modfd path patches in; the whitelist entry names it (offset 0,
 * single buffer, 32-bit, the buffer's length), so the TA may map it.
 */
static bool
gf_send(uint32_t app_id, uint8_t *cmd, uint32_t len, const char *name)
{
	uint8_t *buf = q_va + OFF_CMD, *sb = q_va + OFF_SB;
	uint32_t *sgl = (uint32_t *)(q_va + OFF_SGL);
	clock_sec_t sec;
	clock_usec_t usec;
	uint64_t ret[3];
	int64_t x0;

	clock_get_calendar_microtime(&sec, &usec);
	memcpy(buf, cmd, len);
	bzero(sb, 0x40);
	*(uint32_t *)(sb + 0x00) = (uint32_t)(QSEE_POOL_PA + OFF_CMD);
	*(uint32_t *)(sb + 0x08) = len;
	*(uint32_t *)(sb + 0x0c) = ++q_seq;
	*(uint64_t *)(sb + 0x10) = (uint64_t)sec * 1000 + usec / 1000;
	bzero(sgl, 64);
	sgl[0] = 0x80000000u | 0;                   /* single address, 32-bit, at offset 0 */
	sgl[1] = CMD_SIZE;
	mb();
	const uint64_t t0 = mach_absolute_time();
	if (q_whitelist) {
		/* 0249: the table is 8 entries, 64 bytes (libQSEEComAPI's size) */
		uint64_t a[7] = { app_id, QSEE_POOL_PA + OFF_SB, 0x40, QSEE_POOL_PA + OFF_SB, 0x40, QSEE_POOL_PA + OFF_SGL, 64 };
		x0 = scm_call(FN_SEND_DATA_WL, 0x8887, a, 7, ret);
	} else {
		uint64_t a[5] = { app_id, QSEE_POOL_PA + OFF_SB, 0x40, QSEE_POOL_PA + OFF_SB, 0x40 };
		x0 = scm_call(FN_SEND_DATA, 0x885, a, 5, ret);
	}
	LOG("%s: SEND_DATA%s x0 %lld after %llu ms", name, q_whitelist ? "_WHITELIST" : "", x0, ms_since(t0));
	bool ok = qsee_finish(name, x0, ret, app_id);
	mb();
	memcpy(cmd, buf, len);
	/* envelope +0x1c mirrors the gf result (0249): not a transport failure */
	uint32_t status = *(uint32_t *)(sb + 0x1c), res = *(uint32_t *)(cmd + 0x0c);
	LOG("%s: envelope TEE status %u, gf result %u (0x%x) %s, reset_flag %u, seq %u", name, status, res, res,
	    gf_err_name(res), cmd[0], *(uint32_t *)(sb + 0x0c));
	const uint32_t shown = len <= 0xc0u ? len : 0x40u;
	if (shown < len) {
		LOG("%s:   (%u bytes, the first %u shown)", name, len, shown);
	}
	for (uint32_t i = 0; i < shown; i += 16) {
		char line[64] = "";
		size_t n = 0;
		for (uint32_t j = i; j + 4 <= len && j < i + 16; j += 4) {
			n += snprintf(line + n, sizeof(line) - n, " %08x", *(uint32_t *)(cmd + j));
		}
		LOG("%s:   +%02x%s", name, i, line);
	}
	return ok;
}

static void
gf_header(uint8_t *c, uint32_t len, uint32_t target, uint32_t cmd)
{
	bzero(c, len);
	*(uint32_t *)(c + 0x04) = target;
	*(uint32_t *)(c + 0x08) = cmd;
}

/* WAKEUP (1002,9), 0x20: +0x1d screen index 0xff, +0x1e reset-before-wakeup; out +0x1c "woken" */
static bool
gf_wakeup(uint32_t app_id, bool reset_first, uint32_t *res)
{
	uint8_t c[0x40];
	const char *name = reset_first ? "WAKEUP(reset)" : "WAKEUP";

	gf_header(c, 0x20, GF_TARGET_SENSOR, GF_SENSOR_WAKEUP);
	c[0x1d] = 0xff;
	c[0x1e] = reset_first ? 1 : 0;
	if (!gf_send(app_id, c, 0x20, name)) {
		LOG("%s: the call itself failed", name);
		return false;
	}
	*res = *(uint32_t *)(c + 0x0c);
	LOG("%s: gf result %u %s, woken byte +0x1c = %u", name, *res, gf_err_name(*res), c[0x1c]);
	return true;
}

/* PRE_DETECT / DETECT_SENSOR: retried only on FAILED_AND_RETRY, as SensorDetector does */
static bool
gf_detect_step(uint32_t app_id, uint32_t cmd, uint32_t len, const char *name, uint8_t *c)
{
	clock_sec_t sec;
	clock_usec_t usec;

	for (unsigned i = 0; i < 4; i++) {
		gf_header(c, len, GF_TARGET_SENSOR, cmd);
		if (cmd == GF_SENSOR_PRE_DETECT) {
			clock_get_calendar_microtime(&sec, &usec);
			*(uint64_t *)(c + 0x20) = (uint64_t)sec;
		}
		if (!gf_send(app_id, c, len, name)) {
			LOG("%s: the call itself failed: stop", name);
			return false;
		}
		uint32_t r = *(uint32_t *)(c + 0x0c);
		if (r == 0) {
			return true;
		}
		if (r != GF_FAILED_AND_RETRY) {
			LOG("%s: gf error %u %s: stop", name, r, gf_err_name(r));
			return false;
		}
		LOG("%s: FAILED_AND_RETRY (try %u): again in 10 ms (no reset: 0250)", name, i + 1);
		IOSleep(10);
	}
	LOG("%s: still FAILED_AND_RETRY after 4 tries: stop", name);
	return false;
}

/* HalContext::init from step 7: doResetBeforeWakeup, doWakeup, PRE_DETECT, DETECT_SENSOR */
static bool
sensor_probe(uint32_t app_id)
{
	uint8_t c[0x40];
	uint32_t r = 0;

	fp_diag("before WAKEUP(reset)");
	if (!gf_wakeup(app_id, true, &r)) {
		return false;
	}
	if (r == 0) {
		/* Device::reset(false): another hardware reset pulse */
		LOG("WAKEUP(reset) ok: hardware reset pulse (then %u ms)", q_reset_ms);
		if (!fp_reset_pulse(q_reset_ms)) {
			return false;
		}
	}
	fp_diag("after WAKEUP(reset)");
	LOG("CX %u mV after WAKEUP(reset)", darwin_cx_millivolts());
	if (!gf_wakeup(app_id, false, &r)) {
		return false;
	}
	if (r != 0) {
		LOG("WAKEUP: gf error %u %s: going on to PRE_DETECT for the log", r, gf_err_name(r));
	}
	bool pre = gf_detect_step(app_id, GF_SENSOR_PRE_DETECT, 0x28, "PRE_DETECT", c);
	fp_diag("after PRE_DETECT");
	if (!pre) {
		return false;
	}
	if (!gf_detect_step(app_id, GF_SENSOR_DETECT, 0x2c, "DETECT_SENSOR", c)) {
		return false;
	}
	const uint32_t *info = (const uint32_t *)(c + 0x1c);
	LOG("DETECT_SENSOR: sensor info %08x %08x %08x %08x: TZ talks to the sensor", info[0], info[1], info[2], info[3]);
	return true;
}

/* APP_SHUTDOWN of a loaded goodixfp ("fingerprint" to TZ): 0 done or not loaded, else an errno */
static int
shutdown_app(void)
{
	uint64_t ret[3];

	int64_t id = qsee_lookup(TA_NAME);
	if (id <= 0) {
		return id == 0 ? 0 : EIO;
	}
	uint64_t a[1] = { (uint64_t)id };
	int64_t x0 = scm_call(FN_APP_SHUTDOWN, 0x1, a, 1, ret);
	bool ok = qsee_finish("APP_SHUTDOWN " TA_NAME, x0, ret, (uint32_t)id);
	LOG("APP_SHUTDOWN " TA_NAME " (app %lld): %s", id, ok ? "done" : "FAILED");
	if (ok) {
		q_goodix_id = 0;
	}
	return ok ? 0 : EIO;
}

/* the TA: restart = shutdown a loaded one first (a clean TA state), else reuse it */
static int64_t
ta_ready(bool restart)
{
	if (restart && shutdown_app() != 0) {
		return -1;
	}
	int64_t id = qsee_lookup(TA_NAME);
	if (id < 0) {
		return -1;
	}
	if (id > 0) {
		LOG(TA_NAME " (goodixfp) already loaded: app id %lld (reused)", id);
		return id;
	}
	id = ta_start();
	if (id > 0) {
		LOG("goodixfp started: app id %lld", id);
	}
	return id;
}

static bool
qsee_up(void)
{
	uint64_t wl = 0;

	if (!pool_map()) {
		return false;
	}
	if (q_version != 0) {
		return true;
	}
	if (!qsee_feature(10, &q_version)) {
		LOG("no QSEE version: stop");
		q_version = 0;
		return false;
	}
	q_whitelist = qsee_feature(15, &wl) && wl >= (1ull << 22);
	LOG("QSEE version %llx, whitelist %s (%llx)", q_version, q_whitelist ? "supported" : "NOT supported", wl);
	return true;
}

/*
 * op 7: L9 as the PMIC has it (PM6125, SPMI SID 0, LDO9 at 0x4800: PMIC5 LDO STATUS1 0x08,
 * VSET 0x40/0x41 mV, MODE_CTL 0x45, EN_CTL 0x46). Observer reads only, nothing written. (0193:
 * an SPMI read once hung the audio thread, so this is an op of its own, never part of op 1.)
 */
static int
l9_readback(void)
{
	static const uint8_t regs[] = { 0x04, 0x05, 0x08, 0x40, 0x41, 0x45, 0x46 };
	uint8_t v[sizeof(regs)] = {};
	int e = sweet_spmi_init();
	if (e != 0) {
		LOG("L9: SPMI not available (%d)", e);
		return EIO;
	}
	for (unsigned i = 0; i < sizeof(regs); i++) {
		e = sweet_spmi_read_any(0, 0x4800u + regs[i], &v[i]);
		if (e != 0) {
			LOG("L9: SPMI read 0x%x failed: %d", 0x4800u + regs[i], e);
			return EIO;
		}
	}
	LOG("L9 (PM6125 0x4800): type %02x subtype %02x status1 %02x (ready %u), vset %u mV, mode %02x, en_ctl %02x (%s)", v[0],
	    v[1], v[2], v[2] >> 7, v[3] | (unsigned)v[4] << 8, v[5], v[6], (v[6] & 0x80) ? "enabled" : "not enabled by apps");
	return 0;
}

/* op 1 (restart true) / op 5 (reuse a loaded goodixfp) / op 6 (restart, slow power timings) */
static int
milestone(bool restart, bool slow)
{
	const uint64_t t0 = mach_absolute_time();

	q_settle_ms = slow ? 100 : 20;
	q_reset_ms = slow ? 120 : 60;
	LOG("milestone 1b begins (%s, %s timings: %u ms settle, %u ms after reset)", restart ? "clean TA restart" :
	    "reusing a loaded TA", slow ? "slow" : "normal", q_settle_ms, q_reset_ms);
	if (!qsee_up()) {
		return EIO;
	}
	int64_t km = qsee_lookup("keymaster64");
	LOG("keymaster64: %s %lld", km > 0 ? "loaded, app id" : km == 0 ? "not loaded" : "lookup failed", km);
	if (km < 0) {
		return EIO;
	}

	/* the crypto engine's clock, as qseecom votes it (core_clk_src: RPM "ce" 0, ce-opp-freq 192 MHz) */
	int ce = topaz_rpm_vote(0, 0x00006563, 0, 0x007a484b, 192000);
	LOG("RPM ce clock 192 MHz, active set: %d (0: taken)", ce);

	if (!fp_power_on()) {
		LOG("sensor power-up failed: stop");
		fp_power_off();
		return EIO;
	}
	int64_t id = ta_ready(restart);
	if (id <= 0) {
		LOG("goodixfp not available: stop");
		fp_power_off();
		return ENOEXEC;
	}
	q_goodix_id = (uint32_t)id;
	if (!sensor_probe((uint32_t)id)) {
		fp_power_off();
		LOG("milestone 1b failed at the sensor (%llu ms); goodixfp stays loaded (op 3 unloads it)", ms_since(t0));
		return EIO;
	}
	LOG("milestone 1b done in %llu ms: sensor powered, goodixfp app %u (op 2 powers the sensor off)", ms_since(t0), q_goodix_id);
	return 0;
}

/* ---------------------------------------------------------------- 0253: files (listener 10) */

/*
 * The TA's files (persist/goodix/..., fpdata/...) come from a RAM store that user space fills through
 * kern.sweet_qsee_file ("name\0bytes"; empty bytes clear it). The TA sees them by basename. All its
 * writes, creates, removes and renames change the RAM copy only (an overlay, logged): nothing
 * reaches any disk. kern.sweet_qsee_files lists the store.
 */
struct qfile {
	char     name[64];
	uint8_t *data;
	uint32_t len, cap;
	bool     used, dirty, from_user;
};
static struct qfile q_files[QF_MAX_FILES];
static struct { int file; uint32_t pos; bool used; } q_fds[QF_NFD];
static int q_errno;
static uint32_t q_fs_reqs;
static bool q_lsnr_tried, q_inited;
static uint32_t q_auth_retries;                 /* 0258: SENSOR_INIT out +0x40 */
static int fp_enum(const char *when);           /* 0259 */
static char q_file_sel[64];                     /* 0258: kern.sweet_qsee_filesel */
static uint8_t q_cmd[0x400];                    /* the biggest command here: SENSOR_INIT, 0x2c0 */

static inline uint32_t get32(const uint8_t *p, uint32_t o) { uint32_t v; memcpy(&v, p + o, 4); return v; }
static inline void put32(uint8_t *p, uint32_t o, uint32_t v) { memcpy(p + o, &v, 4); }
static inline void put64(uint8_t *p, uint32_t o, uint64_t v) { memcpy(p + o, &v, 8); }

static void
qsee_lock_init(void)
{
	if (q_lock == NULL) {
		IOLock *l = IOLockAlloc();
		if (!OSCompareAndSwapPtr(NULL, l, (void * volatile *)&q_lock)) {
			IOLockFree(l);
		}
	}
}

static bool
qsee_enabled(void)
{
	static int enabled = -1;
	if (enabled < 0) {
		int v = 0;
		enabled = PE_parse_boot_argn("qsee", &v, sizeof(v)) && v != 0;
	}
	return enabled != 0;
}

static uint32_t
qf_total(void)
{
	uint32_t t = 0;
	for (unsigned i = 0; i < QF_MAX_FILES; i++) {
		t += q_files[i].used ? q_files[i].cap : 0;
	}
	return t;
}

/* the basename of a 256-byte path field (bounded: never reads past it) */
static void
qf_basename(const uint8_t *p, char out[64])
{
	char path[257];
	memcpy(path, p, 256);
	path[256] = 0;
	const char *b = path;
	for (const char *c = path; *c != 0; c++) {
		if (*c == '/') {
			b = c + 1;
		}
	}
	strlcpy(out, b, 64);
}

static int
qf_find(const char *name)
{
	for (int i = 0; i < QF_MAX_FILES; i++) {
		if (q_files[i].used && strcmp(q_files[i].name, name) == 0) {
			return i;
		}
	}
	return -1;
}

static int
qf_create(const char *name)
{
	if (name[0] == 0) {
		return -1;
	}
	for (int i = 0; i < QF_MAX_FILES; i++) {
		if (!q_files[i].used) {
			bzero(&q_files[i], sizeof(q_files[i]));
			strlcpy(q_files[i].name, name, sizeof(q_files[i].name));
			q_files[i].used = true;
			return i;
		}
	}
	return -1;
}

/* room for need bytes (exact: what user space gives; else doubling from 64 KB), within the caps */
static bool
qf_reserve(int i, uint32_t need, bool exact)
{
	struct qfile *f = &q_files[i];
	if (need <= f->cap) {
		return true;
	}
	if (need > QF_FILE_MAX) {
		return false;
	}
	uint32_t cap = exact ? need : MAX(MAX(need, f->cap * 2), 0x10000u);
	cap = MIN(cap, QF_FILE_MAX);
	if (qf_total() - f->cap + cap > QF_TOTAL_MAX) {
		return false;
	}
	uint8_t *d = (uint8_t *)IOMalloc(cap);
	if (d == NULL) {
		return false;
	}
	if (f->data != NULL) {
		memcpy(d, f->data, f->len);
		IOFree(f->data, f->cap);
	}
	f->data = d;
	f->cap = cap;
	return true;
}

static void
qf_free(int i)
{
	if (q_files[i].data != NULL) {
		IOFree(q_files[i].data, q_files[i].cap);
	}
	bzero(&q_files[i], sizeof(q_files[i]));
	for (unsigned k = 0; k < QF_NFD; k++) {
		if (q_fds[k].used && q_fds[k].file == i) {
			q_fds[k].file = -1;
		}
	}
}

static int
qf_fd(int fd)
{
	int k = fd - QF_FD_BASE;
	if (k < 0 || k >= QF_NFD || !q_fds[k].used || q_fds[k].file < 0 || !q_files[q_fds[k].file].used) {
		return -1;
	}
	return k;
}

/* kern.sweet_qsee_file: "name\0bytes" from user space; no bytes: the file is dropped */
extern "C" int
sweet_qsee_file_put(const uint8_t *buf, uint32_t len)
{
	uint32_t nl = 0;

	if (!qsee_enabled()) {
		return ENODEV;
	}
	while (nl < len && nl < 64 && buf[nl] != 0) {
		nl++;
	}
	if (nl == 0 || nl >= 64 || nl >= len) {
		return EINVAL;
	}
	char name[64];
	memcpy(name, buf, nl);
	name[nl] = 0;
	if (strchr(name, '/') != NULL) {
		return EINVAL;
	}
	const uint8_t *data = buf + nl + 1;
	uint32_t dlen = len - nl - 1;
	if (dlen > QF_FILE_MAX) {
		return EFBIG;
	}
	qsee_lock_init();
	IOLockLock(q_lock);
	int r = 0, i = qf_find(name);
	if (dlen == 0) {
		if (i >= 0) {
			qf_free(i);
		}
		LOG("file %s: cleared", name);
	} else {
		if (i < 0) {
			i = qf_create(name);
		}
		if (i < 0) {
			r = ENOSPC;
		} else {
			q_files[i].len = 0;
			if (!qf_reserve(i, dlen, true)) {
				r = ENOSPC;
			} else {
				memcpy(q_files[i].data, data, dlen);
				q_files[i].len = dlen;
				q_files[i].dirty = false;
				q_files[i].from_user = true;
			}
		}
		LOG("file %s: %u bytes from user space: %s (store %u bytes)", name, dlen, r == 0 ? "kept" : "NO ROOM", qf_total());
	}
	IOLockUnlock(q_lock);
	return r;
}

/* kern.sweet_qsee_files: "name size dirty user\n" per file; returns the length (always terminated) */
extern "C" uint32_t
sweet_qsee_files_list(char *out, uint32_t max)
{
	uint32_t n = 0;
	if (max == 0) {
		return 0;
	}
	out[0] = 0;
	if (q_lock == NULL) {
		return 0;
	}
	IOLockLock(q_lock);
	for (unsigned i = 0; i < QF_MAX_FILES && n + 1 < max; i++) {
		if (q_files[i].used) {
			int w = snprintf(out + n, max - n, "%s %u %s %s\n", q_files[i].name, q_files[i].len,
			    q_files[i].dirty ? "dirty" : "clean", q_files[i].from_user ? "user" : "ta");
			if (w < 0) {
				break;
			}
			n = MIN(n + (uint32_t)w, max - 1);
		}
	}
	IOLockUnlock(q_lock);
	return n;
}

static const char *
fs_cmd_name(uint32_t c)
{
	static const char *const names[] = { "start", "open", "openat", "unlinkat", "fcntl", "creat", "read", "write",
		                             "close", "lseek", "link", "unlink", "rmdir", "fstat", "lstat", "mkdir", "testdir",
		                             "telldir", "remove", "chown_chmod", "unused", "sync", "rename", "par_free_size",
		                             "dir_open", "dir_read", "dir_close", "get_errno" };
	return c >= 0x201 && c < 0x201 + sizeof(names) / sizeof(names[0]) ? names[c - 0x201] : "?";
}

static int32_t
fs_open(const char *name, uint32_t flags, int *e)
{
	int i = qf_find(name);
	if (i < 0) {
		if ((flags & 0x40) == 0) {             /* O_CREAT */
			*e = ENOENT;
			return -1;
		}
		i = qf_create(name);
		if (i < 0) {
			*e = ENOSPC;
			return -1;
		}
		q_files[i].dirty = true;
	}
	if ((flags & 0x200) != 0 && (flags & 3) != 0) {  /* O_TRUNC, for writing */
		q_files[i].len = 0;
		q_files[i].dirty = true;
	}
	for (unsigned k = 0; k < QF_NFD; k++) {
		if (!q_fds[k].used) {
			q_fds[k].used = true;
			q_fds[k].file = i;
			q_fds[k].pos = (flags & 0x400) != 0 ? q_files[i].len : 0;   /* O_APPEND */
			return QF_FD_BASE + (int32_t)k;
		}
	}
	*e = EMFILE;
	return -1;
}

static void
fs_stat(uint8_t *b, int i)
{
	bzero(b + 4, 96);
	put32(b, 4 + 16, 0x8180);                   /* st_mode: S_IFREG | 0600 */
	put32(b, 4 + 20, 1);                        /* st_nlink */
	put64(b, 4 + 44, q_files[i].len);           /* st_size */
	put32(b, 4 + 52, 4096);                     /* st_blksize */
	put64(b, 4 + 56, (q_files[i].len + 511) / 512);
}

/* one file-service request in the listener buffer, answered in place (minkipc fs_msg.h layouts) */
static void
fs_serve(void)
{
	uint8_t *b = q_va + OFF_LSB;
	char name[64], name2[64];
	int e = 0;
	int32_t ret = -1;
	uint32_t cmd = get32(b, 0);

	mb();
	q_fs_reqs++;
	{
		static uint32_t seen;
		uint32_t bit = cmd >= 0x201 && cmd < 0x221 ? 1u << (cmd - 0x201) : 0;
		if (bit != 0 && (seen & bit) == 0) {
			seen |= bit;
			LOG("fs first %s request: %08x %08x %08x %08x %08x %08x %08x %08x", fs_cmd_name(cmd), get32(b, 0), get32(b, 4),
			    get32(b, 8), get32(b, 12), get32(b, 16), get32(b, 20), get32(b, 24), get32(b, 28));
		}
	}
	static uint32_t last_cmd;
	static int32_t last_fd = -1;
	if (cmd == 0x209 && last_cmd == 0x202 && (int32_t)get32(b, 4) == last_fd) {
		LOG("fs: fd %d closed right after its open: nothing (lseek/fstat/read) reached us in between", last_fd);
	}
	last_cmd = cmd;
	switch (cmd) {
	case 0x202:                                 /* OPEN {path[256]; flags} */
	case 0x203:                                 /* OPENAT {dirfd; path[256]; flags} */
	case 0x206: {                               /* CREAT {path[256]; mode} */
		uint32_t po = cmd == 0x203 ? 8 : 4;
		uint32_t flags = cmd == 0x206 ? 0x241u : get32(b, po + 256);
		qf_basename(b + po, name);
		ret = fs_open(name, flags, &e);
		put32(b, 4, (uint32_t)ret);
		last_fd = ret;
		LOG("fs %s %s flags 0%o -> %d%s", fs_cmd_name(cmd), name, flags, ret, ret < 0 ? (e == ENOENT ? " (no such file)" : " (error)") : "");
		break;
	}
	case 0x207: {                               /* READ {fd; count} -> {buf[20000]; ret@20004} */
		int32_t fd = (int32_t)get32(b, 4);
		uint32_t count = get32(b, 8), n = 0;
		int k = qf_fd(fd);
		if (k < 0) {
			e = EBADF;
		} else {
			struct qfile *f = &q_files[q_fds[k].file];
			uint32_t pos = q_fds[k].pos;
			n = pos < f->len ? MIN(MIN(count, FS_MAX_DATA), f->len - pos) : 0;
			if (n > 0) {
				memcpy(b + 4, f->data + pos, n);
			}
			q_fds[k].pos = pos + n;
			ret = (int32_t)n;
			LOG("fs read %s @%u %u -> %u", f->name, pos, count, n);
		}
		put32(b, 4 + FS_MAX_DATA, (uint32_t)ret);
		if (k < 0) {
			LOG("fs read fd %d: bad fd", fd);
		}
		break;
	}
	case 0x208: {                               /* WRITE {fd; buf[20000]; count@20008} -> {ret} */
		int32_t fd = (int32_t)get32(b, 4);
		uint32_t count = get32(b, 8 + FS_MAX_DATA);
		int k = qf_fd(fd);
		if (k < 0 || count > FS_MAX_DATA) {
			e = k < 0 ? EBADF : EINVAL;
			LOG("fs write fd %d count %u: %s", fd, count, k < 0 ? "bad fd" : "too long");
		} else {
			int fi = q_fds[k].file;
			struct qfile *f = &q_files[fi];
			uint32_t pos = q_fds[k].pos;
			if (!qf_reserve(fi, pos + count, false)) {
				e = ENOSPC;
				LOG("fs write %s @%u %u: NO ROOM in the RAM store", f->name, pos, count);
			} else {
				if (pos > f->len) {
					bzero(f->data + f->len, pos - f->len);
				}
				memcpy(f->data + pos, b + 8, count);
				q_fds[k].pos = pos + count;
				f->len = MAX(f->len, pos + count);
				f->dirty = true;
				ret = (int32_t)count;
				LOG("fs write %s @%u %u (now %u bytes; RAM only)", f->name, pos, count, f->len);
			}
		}
		put32(b, 4, (uint32_t)ret);
		break;
	}
	case 0x209: {                               /* CLOSE {fd} */
		int32_t fd = (int32_t)get32(b, 4);
		int k = fd - QF_FD_BASE;
		if (k >= 0 && k < QF_NFD && q_fds[k].used) {
			q_fds[k].used = false;
			ret = 0;
		} else {
			e = EBADF;
		}
		put32(b, 4, (uint32_t)ret);
		LOG("fs close %d -> %d", fd, ret);
		break;
	}
	case 0x20A: {                               /* LSEEK {fd; off; whence} -> {ret} */
		int32_t fd = (int32_t)get32(b, 4), off = (int32_t)get32(b, 8), whence = (int32_t)get32(b, 12);
		int k = qf_fd(fd);
		if (k < 0 || whence < 0 || whence > 2) {
			e = k < 0 ? EBADF : EINVAL;
		} else {
			int64_t base = whence == 0 ? 0 : whence == 1 ? (int64_t)q_fds[k].pos : (int64_t)q_files[q_fds[k].file].len;
			int64_t np = base + off;
			if (np < 0 || np > (int64_t)QF_FILE_MAX) {
				e = EINVAL;
			} else {
				q_fds[k].pos = (uint32_t)np;
				ret = (int32_t)np;
			}
		}
		put32(b, 4, (uint32_t)ret);
		LOG("fs lseek %d %d whence %d -> %d", fd, off, whence, ret);
		break;
	}
	case 0x204:                                 /* UNLINKAT {dirfd; path} */
	case 0x20C:                                 /* UNLINK {path} */
	case 0x213: {                               /* REMOVE {path} */
		qf_basename(b + (cmd == 0x204 ? 8 : 4), name);
		int i = qf_find(name);
		if (i < 0) {
			e = ENOENT;
		} else {
			qf_free(i);
			ret = 0;
		}
		put32(b, 4, (uint32_t)ret);
		LOG("fs %s %s -> %d (RAM only)", fs_cmd_name(cmd), name, ret);
		break;
	}
	case 0x20E:                                 /* FSTAT {fd} -> {stat; ret@100} */
	case 0x20F: {                               /* LSTAT {path} */
		int i = -1;
		if (cmd == 0x20E) {
			int k = qf_fd((int32_t)get32(b, 4));
			i = k < 0 ? -1 : q_fds[k].file;
			strlcpy(name, i < 0 ? "(bad fd)" : q_files[i].name, sizeof(name));
		} else {
			qf_basename(b + 4, name);
			i = qf_find(name);
		}
		if (i < 0) {
			e = cmd == 0x20E ? EBADF : ENOENT;
			bzero(b + 4, 96);
		} else {
			fs_stat(b, i);
			ret = 0;
		}
		put32(b, 100, (uint32_t)ret);
		LOG("fs %s %s -> %d (size %u)", fs_cmd_name(cmd), name, ret, i < 0 ? 0 : q_files[i].len);
		break;
	}
	case 0x217: {                               /* RENAME {old[256]; new[256]} */
		qf_basename(b + 4, name);
		qf_basename(b + 260, name2);
		int i = qf_find(name), j = qf_find(name2);
		if (i < 0 || name2[0] == 0) {
			e = ENOENT;
		} else {
			if (j >= 0 && j != i) {
				qf_free(j);
			}
			strlcpy(q_files[i].name, name2, sizeof(q_files[i].name));
			q_files[i].dirty = true;
			ret = 0;
		}
		put32(b, 4, (uint32_t)ret);
		LOG("fs rename %s -> %s: %d (RAM only)", name, name2, ret);
		break;
	}
	case 0x205:                                 /* FCNTL */
	case 0x20D:                                 /* RMDIR */
	case 0x210:                                 /* MKDIR */
	case 0x211:                                 /* TESTDIR: every directory "exists" */
	case 0x214:                                 /* CHOWN_CHMOD */
	case 0x216:                                 /* SYNC */
		ret = 0;
		if (cmd == 0x205 || cmd == 0x216) {
			LOG("fs %s fd %d -> 0", fs_cmd_name(cmd), (int32_t)get32(b, 4));
		} else {
			char path[64];
			memcpy(path, b + 4, sizeof(path) - 1);
			path[sizeof(path) - 1] = 0;
			LOG("fs %s %s -> 0", fs_cmd_name(cmd), path);
		}
		put32(b, 4, 0);
		break;
	case 0x218:                                 /* PAR_FR_SIZE -> {u64 size; ret} */
		put64(b, 4, 64ull << 20);
		put32(b, 12, 0);
		ret = 0;
		LOG("fs par_free_size -> 64 MB");
		break;
	case 0x219:                                 /* DIR_OPEN -> {u64 pdir; ret} */
		put64(b, 4, 0);
		put32(b, 12, (uint32_t)-1);
		e = ENOENT;
		LOG("fs dir_open: not supported -> -1");
		break;
	case 0x21A:                                 /* DIR_READ -> {dirent(275); ret} */
		put32(b, 4 + 275, (uint32_t)-1);
		LOG("fs dir_read: not supported -> -1");
		break;
	case 0x21B:                                 /* DIR_CLOSE */
		put32(b, 4, 0);
		ret = 0;
		break;
	case 0x21C:                                 /* GET_ERRNO -> {ret = errno} */
		put32(b, 4, (uint32_t)q_errno);
		LOG("fs get_errno -> %d", q_errno);
		ret = 0;
		e = q_errno;
		break;
	default:
		put32(b, 4, (uint32_t)-1);
		LOG("fs: unknown request %x -> -1", cmd);
		break;
	}
	if (ret < 0) {
		q_errno = e != 0 ? e : EIO;
	}
	mb();
}

/* listener 10 with its buffer in the pool (once per boot: TZ keeps it) */
static bool
fs_register(void)
{
	uint64_t ret[3];

	if (q_lsnr_ok || q_lsnr_tried) {
		return q_lsnr_ok;
	}
	q_lsnr_tried = true;
	bzero(q_va + OFF_LSB, LSB_SIZE);
	mb();
	uint64_t a[3] = { FS_LISTENER, QSEE_POOL_PA + OFF_LSB, LSB_SIZE };
	int64_t x0 = scm_call(FN_REG_LISTENER, 0x83, a, 3, ret);
	LOG("listener %u: REGISTER (smcinvoke id) buffer %llx %u bytes: x0 %lld, result %d", FS_LISTENER, QSEE_POOL_PA + OFF_LSB,
	    LSB_SIZE, x0, (int32_t)ret[0]);
	if (x0 != 0) {
		x0 = scm_call(FN_REG_LISTENER_OLD, 0x83, a, 3, ret);
		LOG("listener %u: REGISTER (legacy id): x0 %lld, result %d", FS_LISTENER, x0, (int32_t)ret[0]);
	}
	q_lsnr_ok = x0 == 0 && (uint32_t)ret[0] == RES_SUCCESS;
	LOG("listener %u (file service): %s", FS_LISTENER, q_lsnr_ok ? "registered" : "NOT registered");
	return q_lsnr_ok;
}

/* listener 0x7000 (GP file service, minkipc gpfs_msg.h): requests answered in place */
static void
gp_serve(void)
{
	uint8_t *b = q_va + OFF_GSB;
	char name[64], name2[64];
	uint32_t cmd = get32(b, 0);
	int32_t err = -1;
	uint32_t n = 0;

	mb();
	q_fs_reqs++;
	{
		/* the first three requests of each command id raw, before anything is answered in place */
		static uint8_t dumps[16];
		if (cmd < 16 && dumps[cmd] < 3) {
			dumps[cmd]++;
			LOG("gpfs raw request, command %u:", cmd);
			LOG("gpfs raw +000: %08x %08x %08x %08x %08x %08x %08x %08x", get32(b, 0), get32(b, 4), get32(b, 8),
			    get32(b, 12), get32(b, 16), get32(b, 20), get32(b, 24), get32(b, 28));
			LOG("gpfs raw +256: %08x %08x %08x %08x %08x %08x %08x %08x", get32(b, 256), get32(b, 260), get32(b, 264),
			    get32(b, 268), get32(b, 272), get32(b, 276), get32(b, 280), get32(b, 284));
		}
	}
	if (cmd == 0 && get32(b, 264) > 0 && get32(b, 264) <= GSB_SIZE - 12) {
		/* this TZ sends its reads with command id 0: a {path; offset; count} read in every other respect */
		LOG("gpfs: command 0 with a read's shape (offset %d count %u): served as PERSIST_FILE_READ", (int32_t)get32(b, 260),
		    get32(b, 264));
		cmd = 8;
	} else if (cmd == 1 || cmd == 5 || cmd == 9) {
		/* 0257: command 1 = the old DATA_FILE_WRITE ({path; offset; count; backup; data@272}) */
		uint32_t count = get32(b, 264);
		if (count > GSB_SIZE - 272) {
			/* not a write's shape: take it, store nothing */
			put32(b, 4, 0);
			put32(b, 8, count);
			LOG("gpfs: command %u with count %u does not fit: answered err 0, written %u, NOTHING stored", cmd, count, count);
			mb();
			return;
		}
		if (cmd == 1) {
			LOG("gpfs: command 1 (old DATA_FILE_WRITE) served as a write");
			cmd = 9;
		}
	} else if (cmd == 2 || cmd == 3) {
		LOG("gpfs: command %u (old DATA_FILE_%s) served as such", cmd, cmd == 2 ? "REMOVE" : "RENAME");
		cmd = cmd == 2 ? 10 : 11;
	}
	switch (cmd) {
	case 4:                                     /* DATA_FILE_READ */
	case 8: {                                   /* PERSIST_FILE_READ {path; off@260; count@264} -> {err@4; n@8; data@12} */
		qf_basename(b + 4, name);
		int32_t off = (int32_t)get32(b, 260);
		uint32_t count = get32(b, 264);
		int i = qf_find(name);
		if (i < 0) {
			err = -2;
		} else if (off < 0) {
			err = -22;
		} else {
			struct qfile *f = &q_files[i];
			count = MIN(count, GSB_SIZE - 12);
			n = (uint32_t)off < f->len ? MIN(count, f->len - (uint32_t)off) : 0;
			if (n > 0) {
				memcpy(b + 12, f->data + off, n);
			}
			err = 0;
		}
		put32(b, 4, (uint32_t)err);
		put32(b, 8, n);
		LOG("gpfs read(%u) %s @%d %u -> err %d, %u bytes", cmd, name, off, get32(b, 264), err, n);
		break;
	}
	case 5:                                     /* DATA_FILE_WRITE */
	case 9: {                                   /* PERSIST_FILE_WRITE {path; off@260; count@264; backup@268; data@272} */
		qf_basename(b + 4, name);
		int32_t off = (int32_t)get32(b, 260);
		uint32_t count = get32(b, 264), backup = get32(b, 268);
		int i = qf_find(name);
		if (off < 0 || count > GSB_SIZE - 272) {
			err = -22;
		} else {
			if (i < 0) {
				i = qf_create(name);
			}
			if (i < 0 || !qf_reserve(i, (uint32_t)off + count, false)) {
				err = -28;
			} else {
				struct qfile *f = &q_files[i];
				if ((uint32_t)off > f->len) {
					bzero(f->data + f->len, (uint32_t)off - f->len);
				}
				memcpy(f->data + off, b + 272, count);
				f->len = MAX(f->len, (uint32_t)off + count);
				f->dirty = true;
				n = count;
				err = 0;
			}
		}
		put32(b, 4, (uint32_t)err);
		put32(b, 8, n);
		LOG("gpfs write(%u) %s @%d %u backup %u -> err %d, %u bytes (RAM only)", cmd, name, off, count, backup, err, n);
		break;
	}
	case 6:                                     /* DATA_FILE_REMOVE */
	case 10: {                                  /* PERSIST_FILE_REMOVE {path} -> {err} */
		qf_basename(b + 4, name);
		int i = qf_find(name);
		if (i < 0) {
			err = -2;
		} else {
			qf_free(i);
			err = 0;
		}
		put32(b, 4, (uint32_t)err);
		LOG("gpfs remove(%u) %s -> err %d (RAM only)", cmd, name, err);
		break;
	}
	case 7:                                     /* DATA_FILE_RENAME */
	case 11: {                                  /* PERSIST_FILE_RENAME {from[256]; to[256]} -> {err} */
		qf_basename(b + 4, name);
		qf_basename(b + 260, name2);
		int i = qf_find(name), j = qf_find(name2);
		if (i < 0 || name2[0] == 0) {
			err = -2;
		} else {
			if (j >= 0 && j != i) {
				qf_free(j);
			}
			strlcpy(q_files[i].name, name2, sizeof(q_files[i].name));
			q_files[i].dirty = true;
			err = 0;
		}
		put32(b, 4, (uint32_t)err);
		LOG("gpfs rename(%u) %s -> %s: err %d (RAM only)", cmd, name, name2, err);
		break;
	}
	case 12:                                    /* GPFS_VERSION -> {version; err} */
		put32(b, 4, 2);                         /* GP_FS_VERSION */
		put32(b, 8, 0);
		err = 0;
		LOG("gpfs version -> 2");
		break;
	default:
		put32(b, 4, (uint32_t)-1);
		LOG("gpfs: unknown request %u (%08x %08x %08x %08x) -> err -1", cmd, get32(b, 0), get32(b, 4), get32(b, 8),
		    get32(b, 12));
		break;
	}
	mb();
}

/* listener 0x7000 with its 0x7e000-byte buffer in the pool (once per boot) */
static bool
gp_register(void)
{
	static bool tried;
	uint64_t ret[3];

	if (q_gp_ok || tried) {
		return q_gp_ok;
	}
	tried = true;
	bzero(q_va + OFF_GSB, GSB_SIZE);
	mb();
	uint64_t a[3] = { GPFS_LISTENER, QSEE_POOL_PA + OFF_GSB, GSB_SIZE };
	int64_t x0 = scm_call(FN_REG_LISTENER, 0x83, a, 3, ret);
	LOG("listener 0x%x: REGISTER (smcinvoke id) buffer %llx %u bytes: x0 %lld, result %d", GPFS_LISTENER,
	    QSEE_POOL_PA + OFF_GSB, GSB_SIZE, x0, (int32_t)ret[0]);
	if (x0 != 0) {
		x0 = scm_call(FN_REG_LISTENER_OLD, 0x83, a, 3, ret);
		LOG("listener 0x%x: REGISTER (legacy id): x0 %lld, result %d", GPFS_LISTENER, x0, (int32_t)ret[0]);
	}
	q_gp_ok = x0 == 0 && (uint32_t)ret[0] == RES_SUCCESS;
	LOG("listener 0x%x (GP file service): %s", GPFS_LISTENER, q_gp_ok ? "registered" : "NOT registered");
	return q_gp_ok;
}

/* ---------------------------------------------------------------- 0253: init and one capture */

/* q_cmd with the caller's fields; the gf result, or ~0u when the call itself failed */
static uint32_t
gf_cmd(uint32_t target, uint32_t cmd, uint32_t len, const char *name)
{
	q_cmd[0] = 0;
	put32(q_cmd, 4, target);
	put32(q_cmd, 8, cmd);
	put32(q_cmd, 0x0c, 0);
	if (!gf_send(q_goodix_id, q_cmd, len, name)) {
		LOG("%s (%u,%u): the call itself failed", name, target, cmd);
		return ~0u;
	}
	uint32_t r = get32(q_cmd, 0x0c);
	LOG("%s (%u,%u): gf result %u %s", name, target, cmd, r, gf_err_name(r));
	return r;
}

/* op 10: the TA restarted with the file listener up, then libgf_hal's init after DETECT */
static int
fp_init(void)
{
	uint32_t g;
	const uint64_t t0 = mach_absolute_time();

	q_inited = false;
	if (!qsee_up()) {
		return EIO;
	}
	if (!fs_register()) {
		LOG("op 10: no file listener: stop");
		return EIO;
	}
	if (!gp_register()) {
		LOG("op 10: no GP file listener: stop");
		return EIO;
	}
	int r = milestone(true, false);
	if (r != 0) {
		return r;
	}
	/* SENSOR_INIT: CustomizedSensor::createInitCmd, locked device, no panel white point, product 3 (sapphire) */
	bzero(q_cmd, 0x2c0);
	q_cmd[0x23c] = 0;
	put32(q_cmd, 0x2a8, 0);
	put32(q_cmd, 0x2b0, 3);
	put32(q_cmd, 0x2b4, 12);
	put32(q_cmd, 0x2b8, 0);
	q_cmd[0x2bc] = 1;
	q_cmd[0x2bd] = 0;
	q_cmd[0x2be] = 1;
	g = gf_cmd(1002, 2, 0x2c0, "SENSOR_INIT");
	LOG("SENSOR_INIT: chip type %u (+0x238); config +0x20 %08x %08x %08x %08x crc %08x; +0x138 crc %08x; +0x23d crc %08x",
	    get32(q_cmd, 0x238), get32(q_cmd, 0x20), get32(q_cmd, 0x24), get32(q_cmd, 0x28), get32(q_cmd, 0x2c),
	    crc32(0, q_cmd + 0x20, 0x118), crc32(0, q_cmd + 0x138, 0x100), crc32(0, q_cmd + 0x23d, 0x2a));
	q_auth_retries = get32(q_cmd, 0x40);
	LOG("SENSOR_INIT: auth retries (+0x40) %u%s", q_auth_retries, q_auth_retries == 0 ? " (op 18 uses 2)" : "");
	if (g != 0) {
		goto fail;
	}
	/* ALGO_INIT: CustomizedAlgo::init */
	bzero(q_cmd, 0x30);
	put32(q_cmd, 0x24, 1);
	g = gf_cmd(1001, 0, 0x30, "ALGO_INIT");
	LOG("ALGO_INIT: SPMT flag (+0x24) %u%s, +0x28 %08x%08x", get32(q_cmd, 0x24),
	    get32(q_cmd, 0x24) != 0 ? " (factory SPMT passed)" : " (NOT passed: the HAL would refuse to authenticate)",
	    get32(q_cmd, 0x2c), get32(q_cmd, 0x28));
	if (g != 0) {
		goto fail;
	}
	bzero(q_cmd, 0x1c);
	g = gf_cmd(1000, 13, 0x1c, "AUTH_INIT_FINISHED");
	if (g != 0) {
		goto fail;
	}
	bzero(q_cmd, 0x120);
	put32(q_cmd, 0x1c, 0);
	strlcpy((char *)q_cmd + 0x20, "/data/vendor_de/0/fpdata", 256);
	g = gf_cmd(1000, 0, 0x120, "SET_ACTIVE_GROUP");
	if (g != 0) {
		goto fail;
	}
	q_inited = true;
	(void)fp_enum("op 10");
	LOG("op 10: init done in %llu ms (%u file requests so far; sensor awake, op 11 captures, op 12 stops)", ms_since(t0),
	    q_fs_reqs);
	return 0;
fail:
	LOG("op 10: stopped at gf %u %s after %llu ms (%u file requests); sensor off", g, g == ~0u ? "(call failed)" :
	    gf_err_name(g), ms_since(t0), q_fs_reqs);
	fp_power_off();
	return EIO;
}

/*
 * op 11 (exposure level 1) / op 13 (level 5): FingerprintCore::onAuthDownEvt without the HAL's UI
 * wait (no illumination here): AUTHENTICATE, WAKEUP (onAuthStart), SET_EXPO (captureImage, retry
 * 0), CAPTURE_IMG, ALGO_AUTHENTICATE with the fields the HAL sets (0xa4, its own header), the
 * returned struct, ALGO_KPI, AUTH_CANCEL.
 */
static int
fp_capture(uint8_t expo, int *value)
{
	uint32_t gw = ~0u, ge = ~0u, ga = ~0u, gc = ~0u, gk = ~0u;

	if (!q_inited || q_goodix_id == 0) {
		LOG("op 11: run op 10 first");
		return EAGAIN;
	}
	LOG("capture begins (exposure level %u)", expo);
	bzero(q_cmd, 0x30);
	put32(q_cmd, 0x1c, 0);
	put64(q_cmd, 0x20, 1);
	uint32_t g = gf_cmd(1000, 1, 0x30, "AUTHENTICATE");
	if (g == ~0u) {
		return EIO;
	}
	if (g == 0) {
		bzero(q_cmd, 0x20);
		q_cmd[0x1d] = 0xff;
		gw = gf_cmd(1002, 9, 0x20, "WAKEUP");
		bzero(q_cmd, 0x1c);
		q_cmd[0x10] = expo;
		ge = gf_cmd(1002, 14, 0x1c, "SET_EXPO");
		bzero(q_cmd, 0x28);
		put32(q_cmd, 0x1c, 0);                  /* retry */
		put32(q_cmd, 0x20, 2);                  /* op: authenticate */
		gc = gf_cmd(1002, 3, 0x28, "CAPTURE_IMG");
		if (gc == 0) {
			bzero(q_cmd, 0xa4);
			put32(q_cmd, 0x1c, 0);              /* retry */
			put32(q_cmd, 0x24, 1);              /* auth type */
			q_cmd[0x3c] = 0;
			q_cmd[0x58] = 2;
			put32(q_cmd, 0x90, (uint32_t)-1000); /* temperature unknown */
			put32(q_cmd, 0x94, (uint32_t)-1000); /* light unknown */
			q_cmd[0x9e] = 0;
			q_cmd[0x9f] = 0;
			ga = gf_cmd(1001, 2, 0xa4, "ALGO_AUTHENTICATE");
			for (uint32_t i = 0; i < 0xa4; i += 16) {
				char line[64] = "";
				size_t n = 0;
				for (uint32_t j = i; j + 4 <= 0xa4 && j < i + 16; j += 4) {
					n += snprintf(line + n, sizeof(line) - n, " %08x", get32(q_cmd, j));
				}
				LOG("auth image:   +%02x%s", i, line);
			}
			/* FingerprintCore::notifyAuthSuccess: the finger {gid, fid} at +0x2c, the HAT from +0x3c */
			LOG("auth result: %u %s, gid %u, finger id %u", ga, ga == ~0u ? "-" : gf_err_name(ga), get32(q_cmd, 0x2c),
			    get32(q_cmd, 0x30));
			if (value != NULL && ga != ~0u) {
				*value = ga == 0 ? (int)get32(q_cmd, 0x30) : -(int)ga;
			}
		} else if (value != NULL && gc != ~0u) {
			*value = -(int)gc;
		}
		bzero(q_cmd, 0xbc);
		gk = gf_cmd(1001, 4, 0xbc, "ALGO_KPI");
		if (gk == 0) {
			LOG("KPI: quality %u, valid area %u, match score %u, study %u, key points %u, increase rate %u, overlay %u",
			    get32(q_cmd, 0x1c), get32(q_cmd, 0x20), get32(q_cmd, 0x24), get32(q_cmd, 0x28), get32(q_cmd, 0x2c),
			    get32(q_cmd, 0x30), get32(q_cmd, 0x34));
			LOG("KPI: us raw %u, preprocess %u, feature %u, auth %u", get32(q_cmd, 0x38), get32(q_cmd, 0x40),
			    get32(q_cmd, 0x44), get32(q_cmd, 0x48));
		}
	}
	bzero(q_cmd, 0x1c);
	(void)gf_cmd(1000, 8, 0x1c, "AUTH_CANCEL");
#define GN(x) ((x) == ~0u ? "-" : gf_err_name(x))
	LOG("capture (expo %u): authenticate %u %s, wakeup %u %s, set_expo %u %s, capture %u %s, algo %u %s, kpi %u %s", expo,
	    g, GN(g), gw, GN(gw), ge, GN(ge), gc, GN(gc), ga, GN(ga), gk, GN(gk));
#undef GN
	return 0;
}

/* ---------------------------------------------------------------- 0260: the spot's illumination */

/* n7_38_0c_0a (Lunaris dtbo, qcom,mdss_dsi_panel_n7_38_0c_0a_fhdp_video): mi,mdss-dsi-local-hbm-normal-white-1000nit-command */
static const uint8_t lhbm_on[] = {
	0x39, 0x00, 0x00, 0x40, 0x00, 0x00, 0x03, 0xf0, 0x5a, 0x5a, 0x39, 0x00, 0x00, 0x40, 0x00, 0x00,
	0x02, 0x60, 0x01, 0x39, 0x00, 0x00, 0x40, 0x00, 0x00, 0x02, 0x53, 0x24, 0x39, 0x00, 0x00, 0x40,
	0x00, 0x00, 0x04, 0xb0, 0x01, 0x53, 0xb2, 0x39, 0x00, 0x00, 0x40, 0x00, 0x00, 0x0f, 0xb2, 0x00,
	0x04, 0x7f, 0xf7, 0xff, 0x7f, 0xf7, 0xff, 0x7f, 0xf7, 0xff, 0x7f, 0xff, 0xff, 0x39, 0x00, 0x00,
	0x40, 0x00, 0x00, 0x04, 0xb0, 0x00, 0xb5, 0xb4, 0x39, 0x00, 0x00, 0x40, 0x00, 0x00, 0x04, 0xb4,
	0x01, 0x00, 0x14, 0x39, 0x00, 0x00, 0x40, 0x00, 0x00, 0x04, 0xb0, 0x01, 0x08, 0xb5, 0x39, 0x00,
	0x00, 0x40, 0x00, 0x00, 0x10, 0xb5, 0x02, 0x00, 0x00, 0x00, 0x00, 0x1b, 0x87, 0xd9, 0x28, 0x08,
	0xa1, 0x21, 0xc8, 0x3d, 0x5d, 0x39, 0x00, 0x00, 0x40, 0x00, 0x00, 0x04, 0xb0, 0x01, 0x4e, 0xb2,
	0x39, 0x00, 0x00, 0x40, 0x00, 0x00, 0x06, 0xb2, 0x03, 0x33, 0xaf, 0x3f, 0xff, 0x39, 0x00, 0x00,
	0x40, 0x00, 0x00, 0x04, 0xb0, 0x00, 0x19, 0xf4, 0x39, 0x00, 0x00, 0x40, 0x00, 0x00, 0x02, 0xf4,
	0x1c, 0x39, 0x00, 0x00, 0x40, 0x00, 0x00, 0x04, 0xb0, 0x01, 0x17, 0xb2, 0x39, 0x00, 0x00, 0x40,
	0x00, 0x00, 0x02, 0xb2, 0x01, 0x39, 0x00, 0x00, 0x40, 0x00, 0x00, 0x04, 0xb0, 0x00, 0xbd, 0xb4,
	0x39, 0x00, 0x00, 0x40, 0x00, 0x00, 0x03, 0xb4, 0x03, 0xff, 0x39, 0x00, 0x00, 0x40, 0x00, 0x00,
	0x04, 0xb0, 0x00, 0x36, 0xb4, 0x39, 0x00, 0x00, 0x40, 0x00, 0x00, 0x0d, 0xb4, 0x00, 0x40, 0x14,
	0x02, 0x80, 0x52, 0x0a, 0x41, 0x48, 0x7f, 0xff, 0xff, 0x39, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02,
	0xf7, 0x0b,
};
/* mi,mdss-dsi-local-hbm-off-to-normal-command */
static const uint8_t lhbm_off[] = {
	0x39, 0x00, 0x00, 0x40, 0x00, 0x00, 0x03, 0xf0, 0x5a, 0x5a, 0x39, 0x00, 0x00, 0x40, 0x00, 0x00,
	0x02, 0x53, 0x28, 0x39, 0x00, 0x00, 0x40, 0x00, 0x00, 0x04, 0xb0, 0x01, 0x17, 0xb2, 0x39, 0x00,
	0x00, 0x40, 0x00, 0x00, 0x02, 0xb2, 0x00, 0x39, 0x00, 0x00, 0x40, 0x00, 0x00, 0x04, 0xb0, 0x00,
	0x19, 0xf4, 0x39, 0x00, 0x00, 0x40, 0x00, 0x00, 0x02, 0xf4, 0x0a, 0x39, 0x00, 0x00, 0x40, 0x00,
	0x00, 0x04, 0xb0, 0x01, 0x53, 0xb2, 0x39, 0x00, 0x00, 0x40, 0x00, 0x00, 0x0f, 0xb2, 0x01, 0xc2,
	0x00, 0x40, 0x14, 0x02, 0x80, 0x52, 0x0a, 0x41, 0x48, 0x7f, 0xff, 0xff, 0x39, 0x00, 0x00, 0x40,
	0x00, 0x00, 0x04, 0xb0, 0x00, 0xb5, 0xb4, 0x39, 0x00, 0x00, 0x40, 0x00, 0x00, 0x04, 0xb4, 0x00,
	0x00, 0x14, 0x39, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0xf7, 0x0b,
};
/* mi,mdss-dsi-hbm-on-command (lp mode on Android; sent high speed here) */
static const uint8_t hbm_on[] = {
	0x39, 0x00, 0x00, 0x40, 0x00, 0x00, 0x02, 0x53, 0xe8, 0x39, 0x00, 0x00, 0x40, 0x00, 0x00, 0x03,
	0x51, 0x07, 0xff, 0x39, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0xf7, 0x0b,
};
/* mi,mdss-dsi-hbm-off-command */
static const uint8_t hbm_off[] = {
	0x39, 0x00, 0x00, 0x40, 0x00, 0x00, 0x02, 0x53, 0x28, 0x39, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03,
	0x51, 0x07, 0xff,
};

extern "C" void darwin_panel_spot_set(const uint8_t *on, uint32_t on_length, const uint8_t *off, uint32_t off_length);  /* backlight.c */
extern "C" int darwin_panel_spot(bool on);
extern "C" int darwin_backlight_boost(bool on);

static int
panel_seq(int which)
{
	static const struct { const uint8_t *seq; uint32_t len; const char *what; } t[] = {
		{ lhbm_on, sizeof(lhbm_on), "local HBM on (1000-nit white)" },
		{ lhbm_off, sizeof(lhbm_off), "local HBM off" },
		{ hbm_on, sizeof(hbm_on), "global HBM on" },
		{ hbm_off, sizeof(hbm_off), "global HBM off" },
	};
	/* The panel's own spot; where it cannot be had, all of the panel at its most (SpringBoard then darkens what is not the spot) */
	int f = which <= 1 ? darwin_panel_spot(which == 0) : -1;
	if (f != 0 && f != -2) {
		f = darwin_backlight_boost(which == 0 || which == 2);
	} else if (which == 1) {
		(void)darwin_backlight_boost(false);
	}
	LOG("panel: %s: %s (%d)", t[which].what, f == 0 ? "sent" : f == -1 ? "no DSI path" : f == -2 ? "panel off" : "NOT all done", f);
	return f == 0 ? 0 : f == -2 ? EAGAIN : EIO;
}

/* ops 15 / 20 with arg bit 8: the spot lit before, off after (onBeforeAuthCapture's 3 frames) */
static bool
spot_on(uint32_t arg)
{
	if ((arg & 0x100) == 0) {
		return false;
	}
	(void)panel_seq(0);
	IOSleep(50);
	return true;
}

static void
spot_off(bool on)
{
	if (on) {
		(void)panel_seq(1);
	}
}

/* ---------------------------------------------------------------- 0257: untrusted enroll / auth */

static uint32_t q_enroll_fid;
static unsigned q_enroll_left = ~0u;

/* (1003,3) UNTRUSTED_CFG, 0x120: +0x1c 1 enroll / 0 auth, +0x20 path (none) */
static uint32_t
untrusted_cfg(uint32_t enroll)
{
	bzero(q_cmd, 0x120);
	put32(q_cmd, 0x1c, enroll);
	return gf_cmd(1003, 3, 0x120, enroll ? "UNTRUSTED_CFG(enroll)" : "UNTRUSTED_CFG(auth)");
}

/* op 14: UNTRUSTED_CFG 1, PRE_ENROLL, ENROLL (gid 0, no HAT) */
static int
fp_enroll_begin(void)
{
	if (!q_inited || q_goodix_id == 0) {
		LOG("op 14: run op 10 first");
		return EAGAIN;
	}
	uint32_t gu = untrusted_cfg(1);
	bzero(q_cmd, 0x28);
	uint32_t gp = gf_cmd(1000, 2, 0x28, "PRE_ENROLL");
	LOG("PRE_ENROLL: challenge %08x%08x", get32(q_cmd, 0x24), get32(q_cmd, 0x20));
	bzero(q_cmd, 0x6c);
	put32(q_cmd, 0x1c, 0);
	uint32_t ge = gf_cmd(1000, 3, 0x6c, "ENROLL");
	q_enroll_fid = 0;
	q_enroll_left = ~0u;
	LOG("op 14: untrusted cfg %u %s, pre_enroll %u %s, enroll %u %s", gu, gu == ~0u ? "-" : gf_err_name(gu), gp,
	    gp == ~0u ? "-" : gf_err_name(gp), ge, ge == ~0u ? "-" : gf_err_name(ge));
	return gu == ~0u || gp == ~0u || ge == ~0u ? EIO : 0;
}

/* op 15: one touch; *value = samples remaining, or -gf error */
static int
fp_enroll_touch(int *value)
{
	if (!q_inited || q_goodix_id == 0) {
		LOG("op 15: run op 10 and 14 first");
		return EAGAIN;
	}
	bzero(q_cmd, 0x20);
	q_cmd[0x1d] = 0xff;
	uint32_t gw = gf_cmd(1002, 9, 0x20, "WAKEUP");
	bzero(q_cmd, 0x1c);
	q_cmd[0x10] = 1;
	uint32_t ge = gf_cmd(1002, 14, 0x1c, "SET_EXPO");
	bzero(q_cmd, 0x28);
	put32(q_cmd, 0x1c, 0);                      /* retry */
	put32(q_cmd, 0x20, 1);                      /* op: enroll */
	uint32_t gc = gf_cmd(1002, 3, 0x28, "CAPTURE_IMG");
	if (gw == ~0u || ge == ~0u || gc == ~0u) {
		return EIO;
	}
	if (gc != 0) {
		*value = -(int)gc;
		LOG("op 15: capture %u %s: no enroll step", gc, gf_err_name(gc));
		return 0;
	}
	bzero(q_cmd, 0x38);
	uint32_t ga = gf_cmd(1001, 1, 0x38, "ALGO_ENROLL");
	if (ga == ~0u) {
		return EIO;
	}
	uint32_t gid = get32(q_cmd, 0x1c), fid = get32(q_cmd, 0x20);
	uint16_t left;
	memcpy(&left, q_cmd + 0x28, 2);
	LOG("ALGO_ENROLL: %u %s, gid %u, finger id %u, samples remaining %u", ga, gf_err_name(ga), gid, fid, left);
	if (ga == 0) {
		q_enroll_fid = fid;
		q_enroll_left = left;
		*value = left;
	} else {
		*value = -(int)ga;
	}
	bzero(q_cmd, 0xbc);
	uint32_t gk = gf_cmd(1001, 4, 0xbc, "ALGO_KPI");
	if (gk == 0) {
		LOG("KPI: quality %u, valid area %u, match score %u, study %u, key points %u, increase rate %u, overlay %u",
		    get32(q_cmd, 0x1c), get32(q_cmd, 0x20), get32(q_cmd, 0x24), get32(q_cmd, 0x28), get32(q_cmd, 0x2c),
		    get32(q_cmd, 0x30), get32(q_cmd, 0x34));
	}
	LOG("op 15: enroll step %u %s, finger %u, %u samples to go", ga, gf_err_name(ga), q_enroll_fid, q_enroll_left);
	return 0;
}

/* op 16: SAVE_TEMPLATES (gid 0, the enrolled finger), POST_ENROLL; the store afterwards */
static int
fp_enroll_finish(void)
{
	if (!q_inited || q_goodix_id == 0) {
		LOG("op 16: run op 10 first");
		return EAGAIN;
	}
	if (q_enroll_fid == 0 || q_enroll_left != 0) {
		LOG("op 16: finger %u has %u samples to go: saving anyway", q_enroll_fid, q_enroll_left);
	}
	bzero(q_cmd, 0x24);
	put32(q_cmd, 0x1c, 0);
	put32(q_cmd, 0x20, q_enroll_fid);
	uint32_t gs = gf_cmd(1000, 9, 0x24, "SAVE_TEMPLATES");
	bzero(q_cmd, 0x1c);
	uint32_t gp = gf_cmd(1000, 4, 0x1c, "POST_ENROLL");
	(void)fp_enum("op 16");
	for (unsigned i = 0; i < QF_MAX_FILES; i++) {
		if (q_files[i].used) {
			LOG("store: %s %u bytes %s %s", q_files[i].name, q_files[i].len, q_files[i].dirty ? "dirty" : "clean",
			    q_files[i].from_user ? "user" : "ta");
		}
	}
	LOG("op 16: save %u %s, post_enroll %u %s (finger %u)", gs, gs == ~0u ? "-" : gf_err_name(gs), gp,
	    gp == ~0u ? "-" : gf_err_name(gp), q_enroll_fid);
	return gs == ~0u || gp == ~0u ? EIO : 0;
}

/* op 17: UNTRUSTED_CFG 0, then op 11's capture; *value = the matched finger id, or -gf error */
static int
fp_auth_untrusted(int *value)
{
	if (!q_inited || q_goodix_id == 0) {
		LOG("op 17: run op 10 first");
		return EAGAIN;
	}
	uint32_t gu = untrusted_cfg(0);
	if (gu == ~0u) {
		return EIO;
	}
	*value = 0;
	int r = fp_capture(1, value);
	LOG("op 17: untrusted cfg %u %s, capture path %d, result value %d (finger id, or -gf error)", gu, gf_err_name(gu), r,
	    *value);
	return r;
}

/* ENUMERATE (1000,7) and GET_ID (1000,5), as the HAL calls them after init and after an enroll */
static int
fp_enum(const char *when)
{
	if (q_goodix_id == 0 || q_va == NULL) {
		LOG("%s: enumerate: no TA", when);
		return EAGAIN;
	}
	bzero(q_cmd, 0x70);
	uint32_t ge = gf_cmd(1000, 7, 0x70, "ENUMERATE");
	const uint32_t cnt = ge == 0 ? get32(q_cmd, 0x1c) : 0;
	unsigned n = 0;
	for (unsigned i = 0; i < 10 && ge == 0; i++) {
		uint32_t gid = get32(q_cmd, 0x20 + 4 * i), fid = get32(q_cmd, 0x48 + 4 * i);
		if (gid != 0 || fid != 0) {
			LOG("%s: enumerate slot %u: gid %u, finger id %u", when, i, gid, fid);
			n++;
		}
	}
	bzero(q_cmd, 0x28);
	uint32_t gi = gf_cmd(1000, 5, 0x28, "GET_ID");
	LOG("%s: enumerate %u %s (%u non-zero slots, +0x1c %u), authenticator id %08x%08x (%u %s)", when, ge,
	    ge == ~0u ? "-" : gf_err_name(ge), n, cnt, get32(q_cmd, 0x24), get32(q_cmd, 0x20), gi,
	    gi == ~0u ? "-" : gf_err_name(gi));
	return ge == ~0u || gi == ~0u ? EIO : 0;
}

/* ---------------------------------------------------------------- 0258: auth with retries, file out */

/*
 * op 18: FingerprintCore::onAuthDownEvt's loop. Retry 0 builds the auth struct as op 17 does;
 * later passes send back the struct the TA returned, header and inputs rewritten. Goes on while
 * the result is NOT_MATCH / PREPROCESS_FAILED with +0x9c bit 0 (the TA's retry flag) set.
 * *value = the matched finger id, or -gf error.
 */
extern "C" int sweet_qsee_arg;                /* bsd/dev/sweet_qsee_ctl.c, kern.sweet_qsee_arg */

static int
fp_auth_retry(int *value, uint32_t arg)
{
	static uint8_t auth[0xa4];
	uint32_t r = ~0u;

	if (!q_inited || q_goodix_id == 0) {
		LOG("op 18: run op 10 first");
		return EAGAIN;
	}
	uint32_t max = q_auth_retries == 0 ? 2 : MIN(q_auth_retries, 5u);
	const uint32_t atype = (arg & 0xf) == 0 ? 1 : (arg & 0xf);
	const uint8_t expo = (arg & 0x40) != 0 ? 5 : 1;
	LOG("auth: arg 0x%x: auth type %u, %s, %s, exposure %u, %s, %s", arg, atype,
	    (arg & 0x10) != 0 ? "no UNTRUSTED_CFG(auth)" : "UNTRUSTED_CFG(auth)",
	    (arg & 0x20) != 0 ? "UNTRUSTED_CFG(enroll) first" : "no UNTRUSTED_CFG(enroll)", expo,
	    (arg & 0x80) != 0 ? "no AUTHENTICATE" : "AUTHENTICATE", (arg & 0x100) != 0 ? "spot lit (local HBM)" : "spot not lit");
	uint32_t gu = 0, g = 0;
	if ((arg & 0x10) == 0) {
		gu = untrusted_cfg(0);
	}
	if ((arg & 0x20) != 0 && gu != ~0u) {
		gu = untrusted_cfg(1);
	}
	if ((arg & 0x80) == 0) {
		bzero(q_cmd, 0x30);
		put32(q_cmd, 0x1c, 0);
		put64(q_cmd, 0x20, 1);
		g = gf_cmd(1000, 1, 0x30, "AUTHENTICATE");
	}
	bzero(q_cmd, 0x20);
	q_cmd[0x1d] = 0xff;
	uint32_t gw = gf_cmd(1002, 9, 0x20, "WAKEUP");
	if (gu == ~0u || g == ~0u || gw == ~0u) {
		return EIO;
	}
	*value = -(int)(g != 0 ? g : 1012);
	if (g == 0) {
		bzero(auth, sizeof(auth));
		for (uint32_t retry = 0; retry <= max; retry++) {
			if (retry == 0) {
				bzero(q_cmd, 0x1c);
				q_cmd[0x10] = expo;
				(void)gf_cmd(1002, 14, 0x1c, "SET_EXPO");
			}
			bzero(q_cmd, 0x28);
			put32(q_cmd, 0x1c, retry);
			put32(q_cmd, 0x20, 2);
			uint32_t gc = gf_cmd(1002, 3, 0x28, "CAPTURE_IMG");
			if (gc != 0) {
				r = gc;
				LOG("auth retry %u: capture %u %s: stop", retry, gc, gc == ~0u ? "-" : gf_err_name(gc));
				break;
			}
			memcpy(q_cmd, auth, sizeof(auth));     /* retry 0: zeros; later: what the TA returned */
			put32(q_cmd, 0x0c, 0);
			put32(q_cmd, 0x1c, retry);
			put32(q_cmd, 0x24, atype);
			q_cmd[0x3c] = 0;
			q_cmd[0x58] = 2;
			if (retry == 0) {
				put32(q_cmd, 0x90, (uint32_t)-1000);
				put32(q_cmd, 0x94, (uint32_t)-1000);
			}
			q_cmd[0x9e] = 0;
			q_cmd[0x9f] = 0;
			r = gf_cmd(1001, 2, 0xa4, "ALGO_AUTHENTICATE");
			if (r == ~0u) {
				break;
			}
			memcpy(auth, q_cmd, sizeof(auth));
			uint16_t flag;
			memcpy(&flag, auth + 0x9c, 2);
			LOG("auth retry %u: r %u %s, matched %u, fid %u, retry_flag %u", retry, r, gf_err_name(r), get32(auth, 0x28),
			    get32(auth, 0x30), flag);
			bzero(q_cmd, 0xbc);
			if (gf_cmd(1001, 4, 0xbc, "ALGO_KPI") == 0) {
				LOG("auth retry %u: KPI quality %u, valid area %u, match score %u", retry, get32(q_cmd, 0x1c),
				    get32(q_cmd, 0x20), get32(q_cmd, 0x24));
			}
			if (r == 0 || !((r == 1008 || r == 1011) && (flag & 1))) {
				break;
			}
		}
		if (r == 0) {
			*value = (int)get32(auth, 0x30);
		} else if (r != ~0u) {
			*value = -(int)r;
		}
	}
	bzero(q_cmd, 0x1c);
	(void)gf_cmd(1000, 8, 0x1c, "AUTH_CANCEL");
	LOG("op 18: %s, result %u %s, value %d (max retries %u)", r == 0 ? "MATCH" : "no match", r,
	    r == ~0u ? "-" : gf_err_name(r), *value, max);
	return r == ~0u ? EIO : 0;
}

/* kern.sweet_qsee_filesel: which store file kern.sweet_qsee_fileout returns */
extern "C" int
sweet_qsee_file_select(const char *name)
{
	if (!qsee_enabled()) {
		return ENODEV;
	}
	qsee_lock_init();
	IOLockLock(q_lock);
	strlcpy(q_file_sel, name, sizeof(q_file_sel));
	int i = qf_find(q_file_sel);
	LOG("file %s selected for kern.sweet_qsee_fileout: %s (%u bytes)", q_file_sel, i < 0 ? "NOT in the store" : "found",
	    i < 0 ? 0 : q_files[i].len);
	IOLockUnlock(q_lock);
	return i < 0 ? ENOENT : 0;
}

/* the selected file's length (-1: none), and its bytes (up to max) */
extern "C" int64_t
sweet_qsee_file_out(void *dst, uint32_t max)
{
	int64_t n = -1;
	if (q_lock == NULL) {
		return -1;
	}
	IOLockLock(q_lock);
	int i = q_file_sel[0] != 0 ? qf_find(q_file_sel) : -1;
	if (i >= 0) {
		n = q_files[i].len;
		if (dst != NULL) {
			n = MIN((uint32_t)n, max);
			if (n > 0) {
				memcpy(dst, q_files[i].data, (size_t)n);
			}
		}
	}
	IOLockUnlock(q_lock);
	return n;
}

/* ---------------------------------------------------------------- 0261: fingerprint unlock */

extern "C" int sweet_fod_press;                 /* bsd/dev/sweet_touch.c, kern.sweet_fod_press */
extern "C" uint32_t darwin_passcode_unlocks(void);      /* PasscodeState.cpp */
extern "C" int darwin_passcode_biometric(const char * what);

static volatile uint64_t q_match_abs;           /* mach_absolute_time of the last match (0: none) */
static volatile uint32_t q_match_fid;
static uint32_t q_fod_fails, q_fod_epoch;

/* for SweetKeyStore: the last match if under 3 s old; consume: used up. No lock (op 27 holds q_lock). */
extern "C" bool
sweet_qsee_last_match(uint64_t *age_ms, uint32_t *fid, bool consume)
{
	uint64_t t = q_match_abs;
	if (t == 0) {
		return false;
	}
	uint64_t age = ms_since(t);
	if (age >= 3000) {
		return false;
	}
	*age_ms = age;
	*fid = q_match_fid;
	if (consume) {
		q_match_abs = 0;
	}
	return true;
}

/*
 * op 26: the spot lit (local HBM), then op 20's auth (type 1, UNTRUSTED_CFG 0, exposure 1, retries
 * per SENSOR_INIT) again and again until a match, the finger off the spot for over 150 ms, or 3 s;
 * the spot off on every exit. *value: the finger id (its 32 bits) on a match, -1008 no match,
 * -EINTR the finger lifted first, else -error.
 */
static int
fp_fod_auth(int *value)
{
	if (!q_inited || q_goodix_id == 0) {
		LOGA("op 26: run op 10 first");
		return EAGAIN;
	}
	uint32_t epoch = darwin_passcode_unlocks();
	if (epoch != q_fod_epoch) {
		q_fod_epoch = epoch;
		q_fod_fails = 0;
	}
	if (q_fod_fails >= 5) {
		LOGA("op 26: %u failed fingerprint attempts: passcode required", q_fod_fails);
		return EPERM;
	}
	const uint64_t t0 = mach_absolute_time();
	unsigned tries = 0;
	int v = -1008;
	q_quiet = true;
	(void)panel_seq(0);
	IOSleep(50);
	for (;;) {
		int r1 = 0;
		v = -1008;
		int rr = fp_auth_retry(&r1, 0);
		tries++;
		if (rr != 0) {
			v = -(rr > 0 ? rr : EIO);
			break;
		}
		v = r1;
		if (v != 0 && (v > 0 || v < -5000)) {
			break;                              /* a finger id */
		}
		if (v == 0) {
			v = -1008;
		}
		/* the finger still there? (lifted for over 150 ms: stop) */
		unsigned off_ms = 0;
		while (!sweet_fod_press && off_ms <= 150) {
			IOSleep(10);
			off_ms += 10;
		}
		if (!sweet_fod_press) {
			v = -EINTR;
			break;
		}
		if (ms_since(t0) >= 3000) {
			break;
		}
	}
	(void)panel_seq(1);
	q_quiet = false;
	bool match = v > 0 || v < -5000;
	if (match) {
		q_match_fid = (uint32_t)v;
		q_match_abs = mach_absolute_time();
		q_fod_fails = 0;
	} else if (v == -1008 || v == -1011) {
		q_fod_fails++;
	}
	*value = v;
	LOGA("op 26: %s after %u tries, %llu ms (value %d, finger %u, %u failed attempts)", match ? "MATCH" :
	    v == -EINTR ? "finger lifted" : v == -1008 ? "no match" : "error", tries, ms_since(t0), v,
	    match ? (uint32_t)v : 0, q_fod_fails);
	return 0;
}

/* op 27: unlock by the last match (SweetKeyStore decides) */
static int
fp_bio_unlock(void)
{
	uint64_t age;
	uint32_t fid;
	int r = sweet_qsee_last_match(&age, &fid, true) ? darwin_passcode_biometric("a finger") : EAGAIN;
	LOGA("op 27: fingerprint unlock: %s", r == 0 ? "UNLOCKED" : r == EAGAIN ? "no recent match" : "refused (see SWEET AKS)");
	return r;
}

/* op 12: AUTH_CANCEL, sensor off */
static int
fp_stop(void)
{
	if (q_goodix_id != 0 && q_va != NULL) {
		bzero(q_cmd, 0x1c);
		(void)gf_cmd(1000, 8, 0x1c, "AUTH_CANCEL");
	}
	fp_power_off();
	q_inited = false;
	LOG("op 12: stopped (%u file requests served this boot)", q_fs_reqs);
	return 0;
}

/* kern.sweet_qsee (bsd/dev/sweet_qsee_ctl.c); op < 0: the last result */
extern "C" int
sweet_qsee_op(int op)
{
	int r, value = INT32_MIN;

	if (op < 0) {
		return q_last;
	}
	if (!qsee_enabled()) {
		return ENODEV;
	}
	qsee_lock_init();
	IOLockLock(q_lock);
	darwin_panel_spot_set(lhbm_on, sizeof(lhbm_on), lhbm_off, sizeof(lhbm_off));
	switch (op) {
	case 1:
		r = milestone(true, false);
		break;
	case 2:
		fp_power_off();
		r = 0;
		break;
	case 3:
		r = qsee_up() ? shutdown_app() : EIO;
		break;
	case 4: {
		/* the TA only: shutdown + start, no sensor commands */
		r = EIO;
		if (qsee_up()) {
			int64_t id = ta_ready(true);
			r = id > 0 ? 0 : ENOEXEC;
			LOG("op 4: goodixfp restart: %s (app id %lld)", r == 0 ? "ok" : "FAILED", id);
		}
		break;
	}
	case 5:
		r = milestone(false, false);
		break;
	case 6:
		r = milestone(true, true);
		break;
	case 7:
		r = l9_readback();
		break;
	case 8:
		r = qsee_up() ? (tz_log_register(), q_log_ok ? 0 : EIO) : EIO;
		break;
	case 9:
		r = tz_log_copy();
		break;
	case 10:
		r = fp_init();
		break;
	case 11:
		r = fp_capture(1, NULL);
		break;
	case 13:
		r = fp_capture(5, NULL);
		break;
	case 14:
		r = fp_enroll_begin();
		break;
	case 15:
		{
			bool lit = spot_on((uint32_t)sweet_qsee_arg);
			r = fp_enroll_touch(&value);
			spot_off(lit);
		}
		break;
	case 16:
		r = fp_enroll_finish();
		break;
	case 17:
		r = fp_auth_untrusted(&value);
		break;
	case 18:
		r = fp_auth_retry(&value, 0);
		break;
	case 19:
		r = fp_enum("op 19");
		break;
	case 20:
		{
			bool lit = spot_on((uint32_t)sweet_qsee_arg);
			r = fp_auth_retry(&value, (uint32_t)sweet_qsee_arg);
			spot_off(lit);
		}
		break;
	case 22:
	case 23:
	case 24:
	case 25:
		r = panel_seq(op - 22);
		break;
	case 26:
		r = fp_fod_auth(&value);
		break;
	case 27:
		r = fp_bio_unlock();
		break;
	case 12:
		r = fp_stop();
		break;
	default:
		r = EINVAL;
		break;
	}
	/* ops 15 and 17 leave a value (remaining samples / finger id, or -gf error) for the next read */
	q_last = r == 0 && value != INT32_MIN ? value : r;
	IOLockUnlock(q_lock);
	return r;
}

#else
extern "C" int sweet_qsee_op(int op) { (void)op; return 19; /* ENODEV */ }
#endif
