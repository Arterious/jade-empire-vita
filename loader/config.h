#ifndef JE_CONFIG_H
#define JE_CONFIG_H

/* Constants shared by the loader modules. */

#ifndef JE_VERSION
#define JE_VERSION        "0.1.50"
#endif

/* Everything the loader and the game keep on the card lives here. */
#define DATA_PATH         "ux0:data/jadeempire"
#define LOG_PATH          DATA_PATH "/log.txt"
#define LOG_PREV_PATH     DATA_PATH "/log_prev.txt"
#define SETTINGS_PATH     DATA_PATH "/settings.ini"
#define CFG_PATH          SETTINGS_PATH

/* The game's OBB expansion files (version 1.0.0 of the Android port). */
#define OBB_MAIN_NAME     "main.10.com.aspyr.jadeempire.obb"
#define OBB_PATCH_NAME    "patch.10.com.aspyr.jadeempire.obb"
#define OBB_MAIN_SIZE     1972810065u
#define OBB_PATCH_SIZE    1887370741u
#define OBB_MIN_SIZE      1000000000      /* below this a copy is certainly incomplete */

/* The libraries are loaded at fixed addresses (kubridge reserves the
 * ranges), so the loader's own tables stay out of their way. */
#define LIBCORE_ADDR      0x98000000u     /* libJadeEmpireCore.so */
#define LIBCXX_ADDR       0x99000000u     /* libc++_shared.so */
#define LIBICONV_ADDR     0x99200000u     /* libiconv.so */
#define LIBOBBVFS_ADDR    0x99400000u     /* libObbVfs.so */
#define STUB_THUNKS_ADDR  0x99600000u     /* so_util: unresolved import thunks */
#define PF_THUNKS_ADDR    0x99800000u     /* pf: profiler call thunks */

/* Clocks set at start-up (MHz). */
#define CLOCK_ARM_MHZ     444
#define CLOCK_OC_SEEN_MHZ 470     /* timed faster than this: a plugin overclocks the CPU */
#define CLOCK_BUS_MHZ     222
#define CLOCK_GPU_MHZ     222
#define CLOCK_XBAR_MHZ    166

#endif
