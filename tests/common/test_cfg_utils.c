/* HERMES Modem - Mercury Configuration Utilities
 *
 * Copyright (C) 2026 Rhizomatica
 * Author: Pedro Messetti <pedromessetti.rhizomatica@gmail.com>
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 3, or (at your option)
 * any later version.
 *
 * This software is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 *
 */

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "unity.h"
#include "cfg_utils.h"
#include "hermes_log.h"
#include "cm108_ptt.h"
#include "audioio.h"

static const char *TMP = "test_cfg_roundtrip.ini";

void setUp(void)   { }
void tearDown(void){ unlink(TMP); }

/* Defaults must equal the historical compile-time constants. */
void test_defaults_match_constants(void)
{
    mercury_config c;
    cfg_set_defaults(&c);
    TEST_ASSERT_EQUAL_INT(PTT_METHOD_NONE, c.ptt.method);
    TEST_ASSERT_EQUAL_INT(RADIO_TYPE_NONE, c.ptt.hamlib_model);
    TEST_ASSERT_EQUAL_STRING("", c.ptt.device);
    TEST_ASSERT_EQUAL_INT(2000, c.retry_stagger_ms);
    /* Opt-in: hosts hold transmissions while BUSY is asserted, so this must
     * never switch on under a station that did not ask for it. */
    TEST_ASSERT_FALSE(c.busy_detect);
    TEST_ASSERT_EQUAL_INT(10,   c.busy_threshold_db);
    TEST_ASSERT_EQUAL_INT(3,    c.busy_hysteresis_db);
    TEST_ASSERT_EQUAL_INT(300,  c.busy_on_debounce_ms);
    TEST_ASSERT_EQUAL_INT(1500, c.busy_hang_ms);
    TEST_ASSERT_FALSE(c.busy_reseed_on_hop);   /* opt-in: a trade-off */
    TEST_ASSERT_FALSE(c.pulse_keepalive);      /* opt-in: costs idle CPU */
    TEST_ASSERT_FALSE(c.rx_notch);             /* opt-in: changes the audio */
    TEST_ASSERT_FALSE(c.rx_early_stop);        /* opt-in: can lose a frame */
    TEST_ASSERT_FALSE(c.rx_acq_fold);          /* opt-in: near ties can resolve differently */
    TEST_ASSERT_FALSE(c.verbose);
    TEST_ASSERT_FALSE(c.trace);
    TEST_ASSERT_FALSE(c.log_utc);   /* local time unless asked */
    TEST_ASSERT_EQUAL_INT(20, c.log_max_mb);
    TEST_ASSERT_FALSE(c.log_daily);   /* one file unless asked */
    TEST_ASSERT_EQUAL_INT(30, c.log_keep_days);
    TEST_ASSERT_TRUE(c.call_mfsk500);   /* 1.9.25's CALLs unless asked */
    TEST_ASSERT_FALSE(c.call_scanning);
    TEST_ASSERT_FALSE(c.short_connect);   /* the CALLs as before unless asked */
    TEST_ASSERT_TRUE(c.answer_bw500);   /* BW500 callers answered unless asked */
}

/* The busy detector clears at threshold less hysteresis over the floor; on
 * plain noise the loudest band sits about 4 dB over it, so a pair must leave
 * at least CFG_BUSY_RELEASE_DB_MIN (6 dB), or BUSY may never clear. */
void test_busy_release_level_floor(void)
{
    TEST_ASSERT_EQUAL_INT(6, CFG_BUSY_RELEASE_DB_MIN);
    TEST_ASSERT_TRUE(cfg_busy_release_ok(10, 3));    /* the defaults: 7 dB */
    TEST_ASSERT_TRUE(cfg_busy_release_ok(9, 3));     /* 6 dB: the floor    */
    TEST_ASSERT_TRUE(cfg_busy_release_ok(6, 0));
    TEST_ASSERT_TRUE(cfg_busy_release_ok(40, 20));
    TEST_ASSERT_FALSE(cfg_busy_release_ok(8, 3));    /* 5 dB */
    TEST_ASSERT_FALSE(cfg_busy_release_ok(10, 5));
    TEST_ASSERT_FALSE(cfg_busy_release_ok(3, 3));    /* 0 dB */
    TEST_ASSERT_FALSE(cfg_busy_release_ok(3, 0));    /* the lowest threshold needs no less than 6 */
}

/* Set non-default values, write, read back, assert preserved. */
void test_arq_tunables_roundtrip(void)
{
    mercury_config w;
    cfg_set_defaults(&w);
    w.retry_stagger_ms            = 0;      /* off-switch must round-trip */
    w.ptt.method                  = PTT_METHOD_HAMLIB;
    snprintf(w.ptt.device, sizeof(w.ptt.device), "COM7");
    w.ptt.hamlib_model            = 1049;
    w.ptt.hamlib_serial_speed     = 115200;
    w.ptt.hamlib_log_level        = 3;
    w.busy_detect                 = true;   /* non-default: proves it round-trips */
    w.busy_threshold_db           = 14;
    w.busy_hysteresis_db          = 5;
    w.busy_on_debounce_ms         = 500;
    w.busy_hang_ms                = 2000;
    w.busy_reseed_on_hop          = true;
    w.pulse_keepalive             = true;   /* non-default: proves it round-trips */
    w.rx_notch                    = true;   /* non-default: proves it round-trips */
    w.rx_early_stop               = true;   /* non-default: proves it round-trips */
    w.rx_acq_fold                 = true;   /* non-default: proves it round-trips */
    w.call_mfsk500                = false;  /* non-default: proves it round-trips */
    w.call_scanning               = true;
    w.short_connect               = true;
    w.answer_bw500                = false;  /* non-default: proves it round-trips */
    snprintf(w.input_device, sizeof(w.input_device), "{0.0.1.00000000}.{c64a8dfa}");
    snprintf(w.input_device_name, sizeof(w.input_device_name), "Microphone (3- USB Audio CODEC )");
    snprintf(w.output_device_name, sizeof(w.output_device_name), "Speakers \"A\" (3- USB Audio CODEC )");
    TEST_ASSERT_TRUE(cfg_write(&w, TMP));

    mercury_config r;
    cfg_set_defaults(&r);
    TEST_ASSERT_TRUE(cfg_read(&r, TMP));
    TEST_ASSERT_EQUAL_INT(0,    r.retry_stagger_ms);   /* 0 (off) preserved */
    TEST_ASSERT_EQUAL_INT(PTT_METHOD_HAMLIB, r.ptt.method);
    TEST_ASSERT_EQUAL_STRING("COM7", r.ptt.device);
    TEST_ASSERT_EQUAL_INT(1049, r.ptt.hamlib_model);
    TEST_ASSERT_EQUAL_INT(115200, r.ptt.hamlib_serial_speed);
    TEST_ASSERT_EQUAL_INT(3, r.ptt.hamlib_log_level);
    TEST_ASSERT_TRUE(r.busy_detect);
    TEST_ASSERT_EQUAL_INT(14,   r.busy_threshold_db);
    TEST_ASSERT_EQUAL_INT(5,    r.busy_hysteresis_db);
    TEST_ASSERT_EQUAL_INT(500,  r.busy_on_debounce_ms);
    TEST_ASSERT_EQUAL_INT(2000, r.busy_hang_ms);
    TEST_ASSERT_TRUE(r.busy_reseed_on_hop);
    TEST_ASSERT_TRUE(r.pulse_keepalive);
    TEST_ASSERT_TRUE(r.rx_notch);
    TEST_ASSERT_TRUE(r.rx_early_stop);
    TEST_ASSERT_TRUE(r.rx_acq_fold);
    TEST_ASSERT_FALSE(r.call_mfsk500);
    TEST_ASSERT_TRUE(r.call_scanning);
    TEST_ASSERT_TRUE(r.short_connect);
    TEST_ASSERT_FALSE(r.answer_bw500);
    TEST_ASSERT_EQUAL_STRING("{0.0.1.00000000}.{c64a8dfa}", r.input_device);
    TEST_ASSERT_EQUAL_STRING("Microphone (3- USB Audio CODEC )", r.input_device_name);
    TEST_ASSERT_EQUAL_STRING("Speakers \"A\" (3- USB Audio CODEC )", r.output_device_name);
}

/* A config from before the names reads as before: no names, ids unchanged. */
void test_config_without_device_names_reads_as_before(void)
{
    FILE *f = fopen(TMP, "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs("[main]\ninput_device = \"{0.0.1.00000000}.{c64a8dfa}\"\n", f);
    fclose(f);
    mercury_config r;
    cfg_set_defaults(&r);
    TEST_ASSERT_TRUE(cfg_read(&r, TMP));
    TEST_ASSERT_EQUAL_STRING("{0.0.1.00000000}.{c64a8dfa}", r.input_device);
    TEST_ASSERT_EQUAL_STRING("", r.input_device_name);
    TEST_ASSERT_EQUAL_STRING("", r.output_device_name);
}

void test_legacy_radio_config_maps_to_hamlib_ptt(void)
{
    FILE *f = fopen(TMP, "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs("[main]\nradio_model = 1049\nradio_device = COM3\n"
          "radio_serial_speed = 38400\nhamlib_log_level = 4\n", f);
    fclose(f);

    mercury_config r;
    cfg_set_defaults(&r);
    TEST_ASSERT_TRUE(cfg_read(&r, TMP));
    TEST_ASSERT_EQUAL_INT(PTT_METHOD_HAMLIB, r.ptt.method);
    TEST_ASSERT_EQUAL_INT(1049, r.ptt.hamlib_model);
    TEST_ASSERT_EQUAL_STRING("COM3", r.ptt.device);
    TEST_ASSERT_EQUAL_INT(38400, r.ptt.hamlib_serial_speed);
    TEST_ASSERT_EQUAL_INT(4, r.ptt.hamlib_log_level);
}

void test_explicit_ptt_method_overrides_legacy_backend(void)
{
    FILE *f = fopen(TMP, "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs("[main]\nradio_model = 1049\nradio_device = COM3\n"
          "[ptt]\nmethod = serial_rts\ndevice = COM7\n", f);
    fclose(f);

    mercury_config r;
    cfg_set_defaults(&r);
    r.ptt.serial_line = PTT_LINE_BOTH;
    r.ptt.serial_invert_rts = true;
    r.ptt.serial_invert_dtr = true;
    TEST_ASSERT_TRUE(cfg_read(&r, TMP));
    TEST_ASSERT_EQUAL_INT(PTT_METHOD_SERIAL, r.ptt.method);
    TEST_ASSERT_EQUAL_INT(PTT_LINE_RTS, r.ptt.serial_line);
    TEST_ASSERT_FALSE(r.ptt.serial_invert_rts);
    TEST_ASSERT_FALSE(r.ptt.serial_invert_dtr);
    TEST_ASSERT_EQUAL_STRING("COM7", r.ptt.device);
    /* Backend-specific settings survive method switches. */
    TEST_ASSERT_EQUAL_INT(1049, r.ptt.hamlib_model);
}

void test_invalid_ptt_method_rejects_config(void)
{
    FILE *f = fopen(TMP, "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs("[ptt]\nmethod = carrier_pigeon\n", f);
    fclose(f);

    mercury_config r;
    cfg_set_defaults(&r);
    TEST_ASSERT_FALSE(cfg_read(&r, TMP));
}

void test_partial_config_preserves_preselected_ptt_method(void)
{
    FILE *f = fopen(TMP, "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs("[main]\nui_enabled = true\n", f);
    fclose(f);

    mercury_config r;
    cfg_set_defaults(&r);
    r.ptt.method = PTT_METHOD_SERIAL;
    snprintf(r.ptt.device, sizeof(r.ptt.device), "COM9");
    TEST_ASSERT_TRUE(cfg_read(&r, TMP));
    TEST_ASSERT_EQUAL_INT(PTT_METHOD_SERIAL, r.ptt.method);
    TEST_ASSERT_EQUAL_STRING("COM9", r.ptt.device);
}

/* Out-of-range INI values are rejected (field keeps its pre-read default). */
/* The sbitx field stations run on legacy [main] radio_model = 0.  If that ever
 * stops mapping to hermes_shm they simply never key, silently, on air. */
void test_legacy_radio_model_zero_maps_to_hermes_shm(void)
{
    FILE *f = fopen(TMP, "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs("[main]\nradio_model = 0\n", f);
    fclose(f);

    mercury_config r;
    cfg_set_defaults(&r);
    TEST_ASSERT_TRUE(cfg_read(&r, TMP));
    TEST_ASSERT_EQUAL_INT(PTT_METHOD_HERMES_SHM, r.ptt.method);
    TEST_ASSERT_EQUAL_INT(RADIO_TYPE_NONE, r.ptt.hamlib_model);
}

/* What mercury_cli_parse holds after reading |ini| and before its flags: the
 * file alone. */
static void cfg_from_file(mercury_config *c, const char *ini)
{
    cfg_set_defaults(c);
    cfg_read(c, ini);
}

/* Dump the file at |ini| with |eff| as what the daemon runs with, and return
 * its log in |buf|: the dump's own file sink, from |min_level|.  The component
 * level keeps the dump off stderr; the sink has its own. */
static void dump_to_buf_as(const char *ini, const mercury_config *eff,
                           hermes_log_level_t min_level, char *buf, size_t cap)
{
    static const char *DUMPLOG = "test_cfg_dump.log";
    unlink(DUMPLOG);
    TEST_ASSERT_EQUAL(0, hermes_log_init(1024));
    hermes_log_set_component_level("config", HERMES_LOG_LEVEL_ERROR);
    TEST_ASSERT_EQUAL(0, hermes_log_set_file(DUMPLOG, min_level, false));
    cfg_log_settings(ini, eff);
    hermes_log_shutdown();
    FILE *f = fopen(DUMPLOG, "r");
    TEST_ASSERT_NOT_NULL(f);
    size_t got = fread(buf, 1, cap - 1, f);
    buf[got] = '\0';
    fclose(f);
    unlink(DUMPLOG);
}

/* The file alone: no flag over it. */
static void dump_to_buf(const char *ini, char *buf, size_t cap)
{
    mercury_config eff;
    cfg_from_file(&eff, ini);
    dump_to_buf_as(ini, &eff, HERMES_LOG_LEVEL_INFO, buf, cap);
}

/* The startup dump says what the file set, one line a key, with a key
 * this version no longer reads named and marked ignored -- the log a
 * tester's "why is it on 2300" gets diagnosed from. */
void test_config_dump_reports_what_the_file_sets(void)
{
    /* A file of our own, not the shared TMP: tearDown unlinks TMP. */
    static const char *INI = "test_cfg_dump.ini";
    unlink(INI);
    FILE *f = fopen(INI, "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs("[main]\ncallsign = TESTCFG\nlog_utc = true\n"
          "[arq]\nkeepalive_interval_s = 30\n"
          "[audio]\nrx_early_stp = true\n", f);   /* a typo of rx_early_stop */
    fclose(f);

    char buf[8192] = "";
    dump_to_buf(INI, buf, sizeof buf);
    unlink(INI);

    /* What the file set, as the file wrote it; the key this version no
     * longer reads named and marked; the count excludes it. */
    TEST_ASSERT_NOT_NULL(strstr(buf, "main:callsign = TESTCFG"));
    TEST_ASSERT_NOT_NULL(strstr(buf, "main:log_utc = true"));
    TEST_ASSERT_NOT_NULL(strstr(buf, "arq:keepalive_interval_s = 30 (removed: ignored)"));
    /* A key this version never read is named unknown, not left looking as
     * live as the two that took; the count excludes it and says so. */
    TEST_ASSERT_NOT_NULL(strstr(buf, "audio:rx_early_stp = true (unknown: not read)"));
    TEST_ASSERT_NULL(strstr(buf, "main:callsign = TESTCFG (unknown"));
    TEST_ASSERT_NOT_NULL(strstr(buf, "2 settings, 2 not at default, 1 unknown key not read"));
    TEST_ASSERT_NULL(strstr(buf, "3 settings"));
    /* And a file that is not there: the dump adds one warn line and no
     * settings -- the missing-file case is already loudly reported by the
     * CLI, the dump is not a second voice.  It says that what startup set
     * over the file is not named, rather than leave that unsaid. */
    mercury_config eff;
    cfg_set_defaults(&eff);
    dump_to_buf_as("test_cfg_dump-missing.ini", &eff, HERMES_LOG_LEVEL_INFO,
                   buf, sizeof buf);
    TEST_ASSERT_NOT_NULL(strstr(buf, "cannot re-read test_cfg_dump-missing.ini"));
    TEST_ASSERT_NOT_NULL(strstr(buf, "what startup set over it is not named"));
    TEST_ASSERT_NULL(strstr(buf, "callsign"));
}

/* A flag that replaced a file value, and a value cfg_read did not take as
 * written: the dump says what the daemon runs with, not what the file says. */
void test_config_dump_names_what_overrode_the_file(void)
{
    static const char *INI = "test_cfg_override.ini";
    unlink(INI);
    FILE *f = fopen(INI, "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs("[main]\narq_tcp_base_port = 2300\nsound_system = alsa\n"
          "ui_port = 99999\nlog_utc = true\n", f);
    fclose(f);

    mercury_config eff;
    cfg_from_file(&eff, INI);
    /* What the second getopt pass does with -p 18300 -x null. */
    eff.arq_tcp_base_port = 18300;
    eff.sound_system = AUDIO_SUBSYSTEM_NULL;

    static char buf[8192];
    dump_to_buf_as(INI, &eff, HERMES_LOG_LEVEL_INFO, buf, sizeof buf);
    unlink(INI);

    TEST_ASSERT_NOT_NULL(strstr(buf, "main:arq_tcp_base_port = 2300 (overridden: 18300)"));
    TEST_ASSERT_NOT_NULL(strstr(buf, "main:sound_system = alsa (overridden: null)"));
    /* 99999 is out of range: cfg_read keeps the default, and says so (it
     * used to wrap through the uint16_t to 34463). */
    TEST_ASSERT_NOT_NULL(strstr(buf, "main:ui_port = 99999 (reads as: 10000)"));
    /* A key no flag touched says its value and nothing more. */
    TEST_ASSERT_NOT_NULL(strstr(buf, "main:log_utc = true"));
    TEST_ASSERT_NULL(strstr(buf, "main:log_utc = true ("));
    TEST_ASSERT_NOT_NULL(strstr(buf, "4 settings, 3 not at default"));
}

/* A number with a leading 0 is octal to cfg_read (strtol base 0), 0x hex:
 * the dump says what it reads as, not the line alone as if decimal. */
void test_config_dump_says_an_octal_or_hex_number_reads_otherwise(void)
{
    static const char *INI = "test_cfg_octal.ini";
    unlink(INI);
    FILE *f = fopen(INI, "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs("[main]\nui_port = 010000\narq_tcp_base_port = 0x2134\n", f);
    fclose(f);

    mercury_config eff;
    cfg_from_file(&eff, INI);
    TEST_ASSERT_EQUAL_UINT(4096, eff.ui_port);          /* read as before */
    TEST_ASSERT_EQUAL_INT(8500, eff.arq_tcp_base_port);

    static char buf[8192];
    dump_to_buf_as(INI, &eff, HERMES_LOG_LEVEL_INFO, buf, sizeof buf);
    unlink(INI);

    TEST_ASSERT_NOT_NULL(strstr(buf, "main:ui_port = 010000 (reads as: 4096)"));
    TEST_ASSERT_NOT_NULL(strstr(buf, "main:arq_tcp_base_port = 0x2134 (reads as: 8500)"));
}

/* A flag that sets a key the file does not write (-p 18340 with no
 * arq_tcp_base_port line), and the UI's websocket, which it always turns on:
 * the dump names them too, or "why is it on 18340" has no line to answer it. */
void test_config_dump_names_what_startup_set_beyond_the_file(void)
{
    static const char *INI = "test_cfg_startup.ini";
    unlink(INI);
    FILE *f = fopen(INI, "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs("[main]\ncallsign = PU2ABC\n", f);
    fclose(f);

    mercury_config eff;
    cfg_from_file(&eff, INI);
    eff.arq_tcp_base_port = 18340;                 /* -p 18340 */
    eff.sound_system = AUDIO_SUBSYSTEM_NULL;       /* -x null */
    eff.ui_enabled = true;                         /* the UI's bridge */
    eff.ptt.hamlib_log_level = 3;                  /* -H 3 */

    static char buf[16384];
    dump_to_buf_as(INI, &eff, HERMES_LOG_LEVEL_INFO, buf, sizeof buf);
    unlink(INI);

    TEST_ASSERT_NOT_NULL(strstr(buf, "main:callsign = PU2ABC"));
    TEST_ASSERT_NOT_NULL(strstr(buf,
        "main:arq_tcp_base_port = 18340 (not in the file: set at startup, else 8300)"));
    TEST_ASSERT_NOT_NULL(strstr(buf,
        "main:sound_system = null (not in the file: set at startup, else auto)"));
    TEST_ASSERT_NOT_NULL(strstr(buf,
        "main:ui_enabled = true (not in the file: set at startup, else false)"));
    /* One member, two keys: named once, by the [ptt] key. */
    TEST_ASSERT_NOT_NULL(strstr(buf,
        "ptt:hamlib_log_level = 3 (not in the file: set at startup, else 0)"));
    TEST_ASSERT_NULL(strstr(buf, "main:hamlib_log_level"));
    /* A key startup left alone stays silent. */
    TEST_ASSERT_NULL(strstr(buf, "main:broadcast_tcp_port"));
    TEST_ASSERT_NOT_NULL(strstr(buf, "1 setting, 1 not at default, 4 set at startup"));
}

/* A file that writes the old key for a member a flag then set: its own line
 * says overridden, and the [ptt] key is not named a second time. */
void test_config_dump_names_an_old_key_once(void)
{
    static const char *INI = "test_cfg_alias.ini";
    unlink(INI);
    FILE *f = fopen(INI, "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs("[main]\nhamlib_log_level = 2\n", f);
    fclose(f);

    mercury_config eff;
    cfg_from_file(&eff, INI);
    eff.ptt.hamlib_log_level = 3;                  /* -H 3 */

    static char buf[8192];
    dump_to_buf_as(INI, &eff, HERMES_LOG_LEVEL_INFO, buf, sizeof buf);
    unlink(INI);

    TEST_ASSERT_NOT_NULL(strstr(buf, "main:hamlib_log_level = 2 (overridden: 3)"));
    TEST_ASSERT_NULL(strstr(buf, "ptt:hamlib_log_level"));
    TEST_ASSERT_NULL(strstr(buf, "set at startup"));
}

/* Each of the four old [main] keys shares its row's member with a [ptt] key
 * (cfg_key_aliases): a value startup set is named once for each, whichever
 * side of the file the pair is on.  A pair dropped from the table names its
 * member twice, main: and ptt: -- this is what fails then. */
void test_config_dump_names_each_old_key_once(void)
{
    static const char *INI = "test_cfg_alias_all.ini";
    unlink(INI);
    FILE *f = fopen(INI, "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs("[main]\ncallsign = PU2ABC\n", f);
    fclose(f);

    mercury_config eff;
    cfg_from_file(&eff, INI);
    eff.ptt.method = PTT_METHOD_HAMLIB;                        /* -P hamlib */
    snprintf(eff.ptt.device, sizeof eff.ptt.device, "COM9");   /* -A COM9 */
    eff.ptt.hamlib_log_level = 3;                              /* -H 3 */
    eff.ptt.hamlib_serial_speed = 38400;

    static char buf[16384];
    dump_to_buf_as(INI, &eff, HERMES_LOG_LEVEL_INFO, buf, sizeof buf);
    unlink(INI);

    /* Neither key in the file: named by the [ptt] key, once. */
    TEST_ASSERT_NOT_NULL(strstr(buf,
        "ptt:method = hamlib (not in the file: set at startup, else none)"));
    TEST_ASSERT_NOT_NULL(strstr(buf,
        "ptt:device = COM9 (not in the file: set at startup, else \"\")"));
    TEST_ASSERT_NOT_NULL(strstr(buf,
        "ptt:hamlib_log_level = 3 (not in the file: set at startup, else 0)"));
    TEST_ASSERT_NOT_NULL(strstr(buf,
        "ptt:hamlib_serial_speed = 38400 (not in the file: set at startup, else 0)"));
    TEST_ASSERT_NULL(strstr(buf, "main:radio_model"));
    TEST_ASSERT_NULL(strstr(buf, "main:radio_device"));
    TEST_ASSERT_NULL(strstr(buf, "main:hamlib_log_level"));
    TEST_ASSERT_NULL(strstr(buf, "main:radio_serial_speed"));
    TEST_ASSERT_NOT_NULL(strstr(buf, "1 setting, 1 not at default, 4 set at startup"));

    /* The old keys in the file, none of the [ptt] ones: named by their own
     * lines. */
    f = fopen(INI, "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs("[main]\nradio_model = 1049\nradio_device = COM3\n"
          "radio_serial_speed = 38400\nhamlib_log_level = 2\n", f);
    fclose(f);
    cfg_from_file(&eff, INI);
    eff.ptt.method = PTT_METHOD_SERIAL;
    snprintf(eff.ptt.device, sizeof eff.ptt.device, "COM9");
    eff.ptt.hamlib_log_level = 3;
    eff.ptt.hamlib_serial_speed = 9600;
    dump_to_buf_as(INI, &eff, HERMES_LOG_LEVEL_INFO, buf, sizeof buf);
    unlink(INI);

    TEST_ASSERT_NOT_NULL(strstr(buf, "main:radio_model = 1049 (overridden: serial)"));
    TEST_ASSERT_NOT_NULL(strstr(buf, "main:radio_device = COM3 (overridden: COM9)"));
    TEST_ASSERT_NOT_NULL(strstr(buf, "main:radio_serial_speed = 38400 (overridden: 9600)"));
    TEST_ASSERT_NOT_NULL(strstr(buf, "main:hamlib_log_level = 2 (overridden: 3)"));
    TEST_ASSERT_NULL(strstr(buf, "ptt:"));
    TEST_ASSERT_NULL(strstr(buf, "set at startup"));
}

/* No file at all: the built-in defaults alone log nothing (the CLI has said
 * so already), and a flag over them is named. */
void test_config_dump_without_a_file_names_only_what_startup_set(void)
{
    mercury_config eff;
    cfg_set_defaults(&eff);
    static char buf[8192];
    dump_to_buf_as(NULL, &eff, HERMES_LOG_LEVEL_DEBUG, buf, sizeof buf);
    TEST_ASSERT_NULL(strstr(buf, "[config]"));

    eff.arq_tcp_base_port = 18340;                 /* -p 18340 */
    dump_to_buf_as(NULL, &eff, HERMES_LOG_LEVEL_INFO, buf, sizeof buf);
    TEST_ASSERT_NOT_NULL(strstr(buf,
        "main:arq_tcp_base_port = 18340 (not in the file: set at startup, else 8300)"));
    TEST_ASSERT_NOT_NULL(strstr(buf, "no configuration file read: 1 setting set at startup"));
}

/* A file that no longer reads as it did at startup gives no file-alone
 * config, so what startup set over it cannot be told apart.  The warning
 * says so: the lines do not go missing without a word. */
void test_config_dump_says_when_it_cannot_name_what_startup_set(void)
{
    static const char *INI = "test_cfg_changed.ini";
    unlink(INI);
    FILE *f = fopen(INI, "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs("[main]\narq_tcp_base_port = 2300\n", f);
    fclose(f);

    mercury_config eff;
    cfg_from_file(&eff, INI);
    eff.broadcast_tcp_port = 18310;                /* -b 18310 */

    /* As read at startup: the key startup set is named. */
    static char buf[8192];
    dump_to_buf_as(INI, &eff, HERMES_LOG_LEVEL_INFO, buf, sizeof buf);
    TEST_ASSERT_NOT_NULL(strstr(buf,
        "main:broadcast_tcp_port = 18310 (not in the file: set at startup, else 8100)"));

    /* Changed before the dump, to something cfg_read refuses. */
    f = fopen(INI, "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs("[main]\narq_tcp_base_port = 2300\n[ptt]\nline = bogus\n", f);
    fclose(f);
    dump_to_buf_as(INI, &eff, HERMES_LOG_LEVEL_INFO, buf, sizeof buf);
    unlink(INI);

    TEST_ASSERT_NULL(strstr(buf, "set at startup"));
    TEST_ASSERT_NOT_NULL(strstr(buf, "does not read as it did at startup"));
    TEST_ASSERT_NOT_NULL(strstr(buf, "what startup set over it is not named"));
}

/* ui_port past 65535, or negative, wrapped through the uint16_t (99999
 * listened on 34463).  Out of range keeps the value before; the ends and 0
 * (the default) still read.  A multiple of 2^32 got past that check as
 * well: iniparser_getint cuts the text to an int first, and 4294967296
 * cut is 0, the default. */
void test_ui_port_out_of_range_keeps_the_value_before(void)
{
    static const struct { const char *text; uint16_t want; } cases[] = {
        { "99999", 10000 }, { "65536", 10000 }, { "-1", 10000 },
        { "2147483648", 10000 }, { "4294967296", 10000 },
        { "4294977297", 10000 }, { "-4294967296", 10000 },
        { "0x100002710", 10000 },
        { "65535", 65535 }, { "1", 1 }, { "0", 0 },
    };
    for (size_t k = 0; k < sizeof cases / sizeof cases[0]; k++) {
        FILE *f = fopen(TMP, "w");
        TEST_ASSERT_NOT_NULL(f);
        fprintf(f, "[main]\nui_port = %s\n", cases[k].text);
        fclose(f);
        mercury_config c;
        cfg_set_defaults(&c);
        TEST_ASSERT_TRUE(cfg_read(&c, TMP));
        TEST_ASSERT_EQUAL_UINT16_MESSAGE(cases[k].want, c.ui_port, cases[k].text);
    }

    /* "The value before" is whatever the config held, not only the default:
     * a port it already had stays. */
    FILE *f = fopen(TMP, "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs("[main]\nui_port = 99999\n", f);
    fclose(f);
    mercury_config c;
    cfg_set_defaults(&c);
    c.ui_port = 12345;
    TEST_ASSERT_TRUE(cfg_read(&c, TMP));
    TEST_ASSERT_EQUAL_UINT16(12345, c.ui_port);
}

/* A key written above the first [section] is stored as ":key" and read by
 * nothing: the dump names it, rather than let a missing header pass. */
void test_config_dump_names_a_key_with_no_section(void)
{
    static const char *INI = "test_cfg_nosection.ini";
    unlink(INI);
    FILE *f = fopen(INI, "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs("callsign = NOSEC\n[main]\nlog_utc = true\n", f);
    fclose(f);

    static char buf[8192];
    dump_to_buf(INI, buf, sizeof buf);
    unlink(INI);

    TEST_ASSERT_NOT_NULL(strstr(buf,
        "callsign = NOSEC (unknown: no [section] header: not read)"));
    TEST_ASSERT_NOT_NULL(strstr(buf, "main:log_utc = true"));
    TEST_ASSERT_NOT_NULL(strstr(buf, "1 setting, 1 not at default, 1 unknown key not read"));
}

/* A file the UI saved holds every key, nearly all at its default: those log
 * at DEBUG, so a tester's log shows the handful that differ. */
void test_config_dump_keeps_defaults_at_debug(void)
{
    mercury_config c;
    cfg_set_defaults(&c);
    TEST_ASSERT_TRUE(cfg_write(&c, TMP));

    static char buf[65536];
    dump_to_buf_as(TMP, &c, HERMES_LOG_LEVEL_INFO, buf, sizeof buf);
    TEST_ASSERT_NULL_MESSAGE(strstr(buf, " = "),
                             "no key at its default logs at INFO");
    TEST_ASSERT_NOT_NULL(strstr(buf, "0 not at default"));

    /* Verbose, they are all there. */
    dump_to_buf_as(TMP, &c, HERMES_LOG_LEVEL_DEBUG, buf, sizeof buf);
    TEST_ASSERT_NOT_NULL(strstr(buf, "main:ui_port = 10000"));
    TEST_ASSERT_NOT_NULL(strstr(buf, "main:arq_tcp_base_port = 8300"));

    /* One key away from its default: that one line, and the count says so. */
    c.ui_port = 12345;
    TEST_ASSERT_TRUE(cfg_write(&c, TMP));
    dump_to_buf_as(TMP, &c, HERMES_LOG_LEVEL_INFO, buf, sizeof buf);
    TEST_ASSERT_NOT_NULL(strstr(buf, "main:ui_port = 12345"));
    TEST_ASSERT_NULL(strstr(buf, "main:arq_tcp_base_port = 8300"));
    TEST_ASSERT_NOT_NULL(strstr(buf, "1 not at default"));
}

/* The note comes after the value, and a log message is 480 bytes: a value
 * long enough to push the note out is cut, so the note survives. */
void test_config_dump_keeps_the_note_on_a_long_value(void)
{
    static const char *INI = "test_cfg_long.ini";
    char val[1001];
    memset(val, 'x', 1000);
    val[1000] = '\0';
    unlink(INI);
    FILE *f = fopen(INI, "w");
    TEST_ASSERT_NOT_NULL(f);
    fprintf(f, "[audio]\nrx_early_stp = %s\n", val);   /* a typo: unknown */
    fclose(f);

    static char buf[8192];
    dump_to_buf(INI, buf, sizeof buf);
    unlink(INI);

    TEST_ASSERT_NOT_NULL(strstr(buf, "audio:rx_early_stp = "));
    TEST_ASSERT_NOT_NULL(strstr(buf, " (unknown: not read)"));
    TEST_ASSERT_NULL_MESSAGE(strstr(buf, val), "the value is cut, so the note fits");
}

#ifndef CFG_UTILS_H_PATH
#define CFG_UTILS_H_PATH "../common/cfg_utils.h"
#endif

/* The dump's table of keys this version reads is the header's: every
 * CFG_KEY_* in cfg_utils.h, written to a file, comes back with no
 * "unknown".  A key added to the header and not to the table would log as a
 * typo in every tester's log -- this fails first. */
void test_config_known_keys_cover_the_header(void)
{
    static const char *INI = "test_cfg_known.ini";
    FILE *h = fopen(CFG_UTILS_H_PATH, "r");
    TEST_ASSERT_NOT_NULL_MESSAGE(h, CFG_UTILS_H_PATH);
    FILE *f = fopen(INI, "w");
    TEST_ASSERT_NOT_NULL(f);
    char line[512], sec[64], key[64];
    int nkeys = 0;
    /* One section header per key keeps this independent of ordering. */
    while (fgets(line, sizeof line, h))
    {
        const char *q = strstr(line, "#define CFG_KEY_");
        if (!q) continue;
        q = strchr(q, '"');
        /* A define this scan cannot read is a key it would skip without
         * saying so: fail here instead. */
        TEST_ASSERT_NOT_NULL_MESSAGE(q, line);
        TEST_ASSERT_EQUAL_INT_MESSAGE(2,
            sscanf(q, "\"%63[a-z0-9_]:%63[a-z0-9_]\"", sec, key), line);
        /* Four keys refuse anything but their own spellings, and a refused
         * value stops the read: give those one cfg_read takes. */
        const char *val = "1";
        if (!strcmp(key, "method"))      val = "none";
        else if (!strcmp(key, "line"))   val = "rts";
        else if (!strcmp(key, "invert")) val = "none";
        else if (!strcmp(key, "mode"))   val = "off";
        fprintf(f, "[%s]\n%s = %s\n", sec, key, val);
        nkeys++;
    }
    fclose(h);
    fclose(f);
    TEST_ASSERT_GREATER_THAN_INT_MESSAGE(60, nkeys, "header scan found too few keys");

    static char buf[65536];
    dump_to_buf(INI, buf, sizeof buf);
    unlink(INI);
    TEST_ASSERT_NULL_MESSAGE(strstr(buf, "(unknown: not read)"),
                             "a CFG_KEY_* is missing from the dump's key table");
    TEST_ASSERT_NULL(strstr(buf, "unknown key"));
}

/* And what cfg_write puts in a file is all known: a station that saves its
 * settings from the UI must not get a warning for every line. */
void test_config_written_file_has_no_unknown_keys(void)
{
    mercury_config c;
    cfg_set_defaults(&c);
    TEST_ASSERT_TRUE(cfg_write(&c, TMP));
    static char buf[65536];
    dump_to_buf(TMP, buf, sizeof buf);
    TEST_ASSERT_NULL_MESSAGE(strstr(buf, "(unknown: not read)"), buf);
}

/* "serial_rts" shipped as a method name before DTR and inversion existed and
 * is already in people's mercury.ini.  It has to keep meaning plain RTS. */
void test_serial_rts_alias_still_parses(void)
{
    ptt_method_t m = PTT_METHOD_NONE;
    TEST_ASSERT_TRUE(cfg_ptt_method_parse("serial_rts", &m));
    TEST_ASSERT_EQUAL_INT(PTT_METHOD_SERIAL, m);

    TEST_ASSERT_TRUE(cfg_ptt_method_parse("serial", &m));
    TEST_ASSERT_EQUAL_INT(PTT_METHOD_SERIAL, m);
    TEST_ASSERT_TRUE(cfg_ptt_method_parse("cm108", &m));
    TEST_ASSERT_EQUAL_INT(PTT_METHOD_CM108, m);
    TEST_ASSERT_FALSE(cfg_ptt_method_parse("nonsense", &m));

    ptt_config_t config;
    memset(&config, 0, sizeof(config));
    config.serial_line = PTT_LINE_BOTH;
    config.serial_invert_rts = true;
    config.serial_invert_dtr = true;
    TEST_ASSERT_TRUE(cfg_ptt_config_set_method(&config, "serial_rts"));
    TEST_ASSERT_EQUAL_INT(PTT_METHOD_SERIAL, config.method);
    TEST_ASSERT_EQUAL_INT(PTT_LINE_RTS, config.serial_line);
    TEST_ASSERT_FALSE(config.serial_invert_rts);
    TEST_ASSERT_FALSE(config.serial_invert_dtr);
}

void test_serial_rts_alias_overrides_serial_options(void)
{
    FILE *f = fopen(TMP, "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs("[ptt]\nmethod = serial_rts\nline = both\ninvert = both\n", f);
    fclose(f);

    mercury_config r;
    cfg_set_defaults(&r);
    TEST_ASSERT_TRUE(cfg_read(&r, TMP));
    TEST_ASSERT_EQUAL_INT(PTT_METHOD_SERIAL, r.ptt.method);
    TEST_ASSERT_EQUAL_INT(PTT_LINE_RTS, r.ptt.serial_line);
    TEST_ASSERT_FALSE(r.ptt.serial_invert_rts);
    TEST_ASSERT_FALSE(r.ptt.serial_invert_dtr);
}

/* An AIOC needs both lines driven with RTS inverted; this is the exact config
 * from the AIOC documentation, round-tripped through the INI. */
void test_aioc_serial_config_roundtrips(void)
{
    FILE *f = fopen(TMP, "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs("[ptt]\nmethod = serial\ndevice = /dev/ttyACM0\n"
          "line = both\ninvert = rts\n", f);
    fclose(f);

    mercury_config r;
    cfg_set_defaults(&r);
    TEST_ASSERT_TRUE(cfg_read(&r, TMP));
    TEST_ASSERT_EQUAL_INT(PTT_METHOD_SERIAL, r.ptt.method);
    TEST_ASSERT_EQUAL_STRING("/dev/ttyACM0", r.ptt.device);
    TEST_ASSERT_EQUAL_INT(PTT_LINE_BOTH, r.ptt.serial_line);
    TEST_ASSERT_TRUE(r.ptt.serial_invert_rts);
    TEST_ASSERT_FALSE(r.ptt.serial_invert_dtr);
}

/* Defaults must be the safe/common case: RTS, not inverted, GPIO3. */
void test_ptt_defaults_are_rts_noninverted_gpio3(void)
{
    mercury_config r;
    cfg_set_defaults(&r);
    TEST_ASSERT_EQUAL_INT(PTT_LINE_RTS, r.ptt.serial_line);
    TEST_ASSERT_FALSE(r.ptt.serial_invert_rts);
    TEST_ASSERT_FALSE(r.ptt.serial_invert_dtr);
    TEST_ASSERT_EQUAL_INT(PTT_CM108_GPIO_DEFAULT, r.ptt.cm108_gpio);
    TEST_ASSERT_EQUAL_INT(3, r.ptt.cm108_gpio);
}

void test_invalid_line_and_invert_are_rejected(void)
{
    ptt_line_t line = PTT_LINE_RTS;
    TEST_ASSERT_TRUE(cfg_ptt_line_parse("dtr", &line));
    TEST_ASSERT_EQUAL_INT(PTT_LINE_DTR, line);
    TEST_ASSERT_FALSE(cfg_ptt_line_parse("cts", &line));

    bool ir = false, id = false;
    TEST_ASSERT_TRUE(cfg_ptt_invert_parse("both", &ir, &id));
    TEST_ASSERT_TRUE(ir); TEST_ASSERT_TRUE(id);
    TEST_ASSERT_FALSE(cfg_ptt_invert_parse("sometimes", &ir, &id));
}

/* GPIO PTT (Raspberry Pi): the defaults, the method name, and the chip,
 * line and polarity through the INI; a line that is not a number keeps the
 * default. */
void test_gpio_ptt_config_roundtrips(void)
{
    mercury_config w, r;
    ptt_method_t m = PTT_METHOD_NONE;
    TEST_ASSERT_TRUE(cfg_ptt_method_parse("gpio", &m));
    TEST_ASSERT_EQUAL_INT(PTT_METHOD_GPIO, m);
    TEST_ASSERT_EQUAL_STRING("gpio", cfg_ptt_method_name(PTT_METHOD_GPIO));

    cfg_set_defaults(&w);
    TEST_ASSERT_EQUAL_STRING("/dev/gpiochip0", w.ptt.gpio_chip);
    TEST_ASSERT_EQUAL_UINT(17, w.ptt.gpio_line);
    TEST_ASSERT_FALSE(w.ptt.gpio_invert);

    w.ptt.method = PTT_METHOD_GPIO;
    snprintf(w.ptt.gpio_chip, sizeof(w.ptt.gpio_chip), "/dev/gpiochip4");
    w.ptt.gpio_line = 27;
    w.ptt.gpio_invert = true;
    TEST_ASSERT_TRUE(cfg_write(&w, TMP));
    cfg_set_defaults(&r);
    TEST_ASSERT_TRUE(cfg_read(&r, TMP));
    TEST_ASSERT_EQUAL_INT(PTT_METHOD_GPIO, r.ptt.method);
    TEST_ASSERT_EQUAL_STRING("/dev/gpiochip4", r.ptt.gpio_chip);
    TEST_ASSERT_EQUAL_UINT(27, r.ptt.gpio_line);
    TEST_ASSERT_TRUE(r.ptt.gpio_invert);

    const char *bad[] = { "-1", "abc", "17x" };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        FILE *f = fopen(TMP, "w");
        TEST_ASSERT_NOT_NULL(f);
        fprintf(f, "[ptt]\nmethod = gpio\ngpio_line = %s\n", bad[i]);
        fclose(f);
        cfg_set_defaults(&r);
        TEST_ASSERT_TRUE(cfg_read(&r, TMP));
        TEST_ASSERT_EQUAL_UINT_MESSAGE(PTT_GPIO_LINE_DEFAULT, r.ptt.gpio_line, bad[i]);
    }
}

/* The CM108 wire bytes.  GPIO n is bit n-1: byte 2 is its output value and
 * byte 3 is the output mask, which must remain set when unkeying. */
void test_cm108_report_encoding(void)
{
    unsigned char r[5];

    TEST_ASSERT_EQUAL_INT(0, mercury_cm108_report(true, 3, r));
    TEST_ASSERT_EQUAL_HEX8(0x00, r[0]);
    TEST_ASSERT_EQUAL_HEX8(0x00, r[1]);
    TEST_ASSERT_EQUAL_HEX8(0x04, r[2]);   /* GPIO3 -> bit 2 */
    TEST_ASSERT_EQUAL_HEX8(0x04, r[3]);
    TEST_ASSERT_EQUAL_HEX8(0x00, r[4]);

    TEST_ASSERT_EQUAL_INT(0, mercury_cm108_report(false, 3, r));
    TEST_ASSERT_EQUAL_HEX8(0x00, r[0]);
    TEST_ASSERT_EQUAL_HEX8(0x00, r[1]);
    TEST_ASSERT_EQUAL_HEX8(0x00, r[2]);
    TEST_ASSERT_EQUAL_HEX8(0x04, r[3]);   /* still select GPIO3 for update */
    TEST_ASSERT_EQUAL_HEX8(0x00, r[4]);

    TEST_ASSERT_EQUAL_INT(0, mercury_cm108_report(true, 1, r));
    TEST_ASSERT_EQUAL_HEX8(0x01, r[2]);
    TEST_ASSERT_EQUAL_INT(0, mercury_cm108_report(true, 4, r));
    TEST_ASSERT_EQUAL_HEX8(0x08, r[2]);

    /* Out of range must be refused, not silently clamped. */
    TEST_ASSERT_EQUAL_INT(-1, mercury_cm108_report(true, 0, r));
    TEST_ASSERT_EQUAL_INT(-1, mercury_cm108_report(true, 5, r));
}

void test_cm108_linux_device_path_validation(void)
{
    TEST_ASSERT_TRUE(mercury_cm108_is_hidraw_path("/dev/hidraw0"));
    TEST_ASSERT_TRUE(mercury_cm108_is_hidraw_path("/dev/hidraw123"));

    TEST_ASSERT_FALSE(mercury_cm108_is_hidraw_path(NULL));
    TEST_ASSERT_FALSE(mercury_cm108_is_hidraw_path(""));
    TEST_ASSERT_FALSE(mercury_cm108_is_hidraw_path("/dev/ttyUSB0"));
    TEST_ASSERT_FALSE(mercury_cm108_is_hidraw_path("/dev/hidraw"));
    TEST_ASSERT_FALSE(mercury_cm108_is_hidraw_path("/dev/hidraw0/extra"));
    TEST_ASSERT_FALSE(mercury_cm108_is_hidraw_path("/tmp/hidraw0"));
}

/* arq:answer_bw500 as a user writes it: absent keeps the default (on), and
 * the usual ini spellings of false turn it off. */
void test_answer_bw500_reads_from_ini(void)
{
    const char *offs[] = { "false", "0", "no", "False" };
    for (size_t i = 0; i < sizeof(offs) / sizeof(offs[0]); i++)
    {
        FILE *f = fopen(TMP, "w");
        TEST_ASSERT_NOT_NULL(f);
        fprintf(f, "[arq]\nanswer_bw500 = %s\n", offs[i]);
        fclose(f);
        mercury_config r;
        cfg_set_defaults(&r);
        TEST_ASSERT_TRUE(cfg_read(&r, TMP));
        TEST_ASSERT_FALSE_MESSAGE(r.answer_bw500, offs[i]);
        TEST_ASSERT_TRUE(r.call_mfsk500);   /* its neighbour untouched */
    }

    FILE *f = fopen(TMP, "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs("[arq]\ncall_mfsk500 = false\n", f);
    fclose(f);
    mercury_config r;
    cfg_set_defaults(&r);
    TEST_ASSERT_TRUE(cfg_read(&r, TMP));
    TEST_ASSERT_TRUE(r.answer_bw500);
}

void test_arq_tunables_clamp_rejects_garbage(void)
{
    FILE *f = fopen(TMP, "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs("[arq]\nretry_stagger_ms = 999999\n", f);
    fclose(f);

    mercury_config r;
    cfg_set_defaults(&r);
    TEST_ASSERT_TRUE(cfg_read(&r, TMP));
    TEST_ASSERT_EQUAL_INT(2000, r.retry_stagger_ms);    /* out of 0..5000 -> default kept  */
}

/* An older mercury.ini that still sets removed [arq] keys loads, keeps its
 * other values, and has each removed key noted for the startup warning. */
void test_removed_arq_keys_are_flagged_not_fatal(void)
{
    FILE *f = fopen(TMP, "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs("[arq]\nkeepalive_interval_s = 20\nchannel_guard_ms = 700\n"
          "retry_stagger_ms = 1000\n", f);
    fclose(f);

    mercury_config r;
    cfg_set_defaults(&r);
    TEST_ASSERT_EQUAL_UINT32(0, r.removed_keys);
    TEST_ASSERT_TRUE(cfg_read(&r, TMP));
    TEST_ASSERT_EQUAL_INT(1000, r.retry_stagger_ms);

    int n = 0;
    bool keepalive = false, guard = false;
    for (int k = 0; cfg_removed_key_name(k); k++)
    {
        if (!(r.removed_keys & (1u << k)))
            continue;
        n++;
        keepalive |= strcmp(cfg_removed_key_name(k), "keepalive_interval_s") == 0;
        guard     |= strcmp(cfg_removed_key_name(k), "channel_guard_ms") == 0;
    }
    TEST_ASSERT_EQUAL_INT(2, n);
    TEST_ASSERT_TRUE(keepalive && guard);
}

/* The wss:// certificate paths must be configurable.  They used to be
 * compile-time constants under /etc/ssl, which only root can read on Linux
 * and which do not exist at all on Windows or macOS -- so wss:// could not
 * actually be used, or tested, anywhere but a root Linux box. */
void test_tls_cert_paths_default_to_the_system_locations(void)
{
    mercury_config c;
    cfg_set_defaults(&c);
    TEST_ASSERT_FALSE(c.tls_enabled);                 /* plain ws by default */
    TEST_ASSERT_EQUAL_STRING(CFG_SSL_CERT, c.tls_cert);
    TEST_ASSERT_EQUAL_STRING(CFG_SSL_KEY,  c.tls_key);
}

/* bind_address: every interface unless set, and it survives a write and a read. */
void test_bind_address_defaults_to_every_interface_and_roundtrips(void)
{
    mercury_config w, r;

    cfg_set_defaults(&w);
    TEST_ASSERT_EQUAL_STRING("", w.bind_address);
    snprintf(w.bind_address, sizeof(w.bind_address), "127.0.0.1");
    TEST_ASSERT_TRUE(cfg_write(&w, TMP));

    cfg_set_defaults(&r);
    TEST_ASSERT_TRUE(cfg_read(&r, TMP));
    TEST_ASSERT_EQUAL_STRING("127.0.0.1", r.bind_address);

    w.bind_address[0] = '\0';
    TEST_ASSERT_TRUE(cfg_write(&w, TMP));
    snprintf(r.bind_address, sizeof(r.bind_address), "10.0.0.1");
    TEST_ASSERT_TRUE(cfg_read(&r, TMP));
    TEST_ASSERT_EQUAL_STRING("", r.bind_address);
}

void test_tls_settings_roundtrip(void)
{
    mercury_config w, r;

    cfg_set_defaults(&w);
    w.ui_enabled  = true;
    w.ui_port     = 10131;
    w.tls_enabled = true;
    snprintf(w.tls_cert, sizeof(w.tls_cert), "/home/pi/certs/station.crt");
    snprintf(w.tls_key,  sizeof(w.tls_key),  "/home/pi/certs/station.key");
    TEST_ASSERT_TRUE(cfg_write(&w, TMP));

    cfg_set_defaults(&r);
    TEST_ASSERT_TRUE(cfg_read(&r, TMP));
    TEST_ASSERT_TRUE(r.ui_enabled);
    TEST_ASSERT_EQUAL_INT(10131, r.ui_port);
    TEST_ASSERT_TRUE(r.tls_enabled);
    TEST_ASSERT_EQUAL_STRING("/home/pi/certs/station.crt", r.tls_cert);
    TEST_ASSERT_EQUAL_STRING("/home/pi/certs/station.key", r.tls_key);
}

/* A config that predates these keys must keep working and fall back to the
 * system paths rather than ending up with empty ones, which would fail the
 * TLS setup with a confusing "cannot read certificate ''". */
void test_config_without_tls_keys_keeps_the_defaults(void)
{
    mercury_config r;
    FILE *f = fopen(TMP, "w");

    TEST_ASSERT_NOT_NULL(f);
    fprintf(f, "[main]\nui_enabled = true\nui_port = 10000\nui_protocol = wss\n");
    fclose(f);

    cfg_set_defaults(&r);
    TEST_ASSERT_TRUE(cfg_read(&r, TMP));
    TEST_ASSERT_TRUE(r.tls_enabled);
    TEST_ASSERT_EQUAL_STRING(CFG_SSL_CERT, r.tls_cert);
    TEST_ASSERT_EQUAL_STRING(CFG_SSL_KEY,  r.tls_key);
}

/* The default station callsign persists across restarts via [main] callsign. */
void test_callsign_defaults_empty_and_roundtrips(void)
{
    mercury_config c;
    cfg_set_defaults(&c);
    TEST_ASSERT_EQUAL_STRING("", c.callsign);   /* unset by default */

    mercury_config w, r;
    cfg_set_defaults(&w);
    snprintf(w.callsign, sizeof(w.callsign), "PU2UIT-3");
    TEST_ASSERT_TRUE(cfg_write(&w, TMP));

    cfg_set_defaults(&r);
    TEST_ASSERT_TRUE(cfg_read(&r, TMP));
    TEST_ASSERT_EQUAL_STRING("PU2UIT-3", r.callsign);
}

/* The TNC ports (issue #722): 8300/8100 by default, and what the GUI saves is
 * what the next start reads. */
void test_tcp_ports_default_and_roundtrip(void)
{
    mercury_config c;
    cfg_set_defaults(&c);
    TEST_ASSERT_EQUAL_INT(8300, c.arq_tcp_base_port);
    TEST_ASSERT_EQUAL_INT(8100, c.broadcast_tcp_port);

    mercury_config w, r;
    cfg_set_defaults(&w);
    w.arq_tcp_base_port  = 8400;
    w.broadcast_tcp_port = 8200;
    TEST_ASSERT_TRUE(cfg_write(&w, TMP));

    cfg_set_defaults(&r);
    TEST_ASSERT_TRUE(cfg_read(&r, TMP));
    TEST_ASSERT_EQUAL_INT(8400, r.arq_tcp_base_port);
    TEST_ASSERT_EQUAL_INT(8200, r.broadcast_tcp_port);
}

/* A mercury.ini without the port keys, as an older one may be, keeps the
 * defaults. */
void test_config_without_tcp_ports_keeps_the_defaults(void)
{
    FILE *f = fopen(TMP, "w");
    TEST_ASSERT_NOT_NULL(f);
    fprintf(f, "[main]\nui_enabled = true\n");
    fclose(f);

    mercury_config r;
    cfg_set_defaults(&r);
    TEST_ASSERT_TRUE(cfg_read(&r, TMP));
    TEST_ASSERT_EQUAL_INT(8300, r.arq_tcp_base_port);
    TEST_ASSERT_EQUAL_INT(8100, r.broadcast_tcp_port);
}

/* The three TCP ports on one range check (the #746 review's helper), so
 * the file and the -U/-p/-b flags refuse the same values: the edges are
 * pinned here -- the base tops at 65534 (its data port is base+1), the
 * broadcast and the UI at 65535, ui_port's 0 the default.  Out of range
 * the file keeps the value before, and the startup dump says what the
 * line reads as.  Read as a long: an int had already cut the text, and
 * 4295007296 landed at 40000, a port nobody asked for. */
void test_tcp_port_range_keeps_the_value_and_the_edges_are_pinned(void)
{
    TEST_ASSERT_TRUE(cfg_port_ok(0, CFG_PORT_UI));
    TEST_ASSERT_TRUE(cfg_port_ok(1, CFG_PORT_UI));
    TEST_ASSERT_TRUE(cfg_port_ok(65535, CFG_PORT_UI));
    TEST_ASSERT_FALSE(cfg_port_ok(-1, CFG_PORT_UI));
    TEST_ASSERT_FALSE(cfg_port_ok(65536, CFG_PORT_UI));
    TEST_ASSERT_TRUE(cfg_port_ok(1, CFG_PORT_ARQ_BASE));
    TEST_ASSERT_TRUE(cfg_port_ok(65534, CFG_PORT_ARQ_BASE));
    TEST_ASSERT_FALSE(cfg_port_ok(0, CFG_PORT_ARQ_BASE));
    TEST_ASSERT_FALSE(cfg_port_ok(65535, CFG_PORT_ARQ_BASE));
    TEST_ASSERT_FALSE(cfg_port_ok(-1, CFG_PORT_ARQ_BASE));
    /* No 8300 + 2^32 case here: where long is 32 bits (i386, Windows) the
     * literal is cut to 8300 on its way into cfg_port_ok.  The file case
     * below (4295007296) goes through the real path on every platform. */
    TEST_ASSERT_TRUE(cfg_port_ok(1, CFG_PORT_BROADCAST));
    TEST_ASSERT_TRUE(cfg_port_ok(65535, CFG_PORT_BROADCAST));
    TEST_ASSERT_FALSE(cfg_port_ok(0, CFG_PORT_BROADCAST));
    TEST_ASSERT_FALSE(cfg_port_ok(65536, CFG_PORT_BROADCAST));

    static const char *INI = "test_cfg_ports_range.ini";
    unlink(INI);
    FILE *f = fopen(INI, "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs("[main]\n"
          "arq_tcp_base_port = 4295007296\n"     /* 40000 + 2^32: read as 40000 once cut */
          "broadcast_tcp_port = 0\n"
          "ui_port = 99999\n",
          f);
    fclose(f);

    mercury_config eff;
    cfg_from_file(&eff, INI);
    TEST_ASSERT_EQUAL_INT(8300, eff.arq_tcp_base_port);
    TEST_ASSERT_EQUAL_INT(8100, eff.broadcast_tcp_port);
    TEST_ASSERT_EQUAL_UINT(10000, eff.ui_port);

    static char buf[8192];
    dump_to_buf_as(INI, &eff, HERMES_LOG_LEVEL_INFO, buf, sizeof buf);
    TEST_ASSERT_NOT_NULL(strstr(buf, "main:arq_tcp_base_port = 4295007296 (reads as: 8300)"));
    TEST_ASSERT_NOT_NULL(strstr(buf, "main:broadcast_tcp_port = 0 (reads as: 8100)"));
    TEST_ASSERT_NOT_NULL(strstr(buf, "main:ui_port = 99999 (reads as: 10000)"));

    /* A numeric prefix, a non-number, and an empty value must all keep
     * the previous port, even for ui_port where zero is valid. */
    f = fopen(INI, "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs("[main]\narq_tcp_base_port = 1234junk\nbroadcast_tcp_port =\nui_port = nope\n", f);
    fclose(f);
    cfg_set_defaults(&eff);
    eff.arq_tcp_base_port = 9001;
    eff.broadcast_tcp_port = 9002;
    eff.ui_port = 9003;
    TEST_ASSERT_TRUE(cfg_read(&eff, INI));
    TEST_ASSERT_EQUAL_INT(9001, eff.arq_tcp_base_port);
    TEST_ASSERT_EQUAL_INT(9002, eff.broadcast_tcp_port);
    TEST_ASSERT_EQUAL_UINT(9003, eff.ui_port);

    /* And the edges pass: the file takes what a flag may say. */
    f = fopen(INI, "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs("[main]\n"
          "arq_tcp_base_port = 65534\n"
          "broadcast_tcp_port = 65535\n"
          "ui_port = 0\n",
          f);
    fclose(f);

    cfg_from_file(&eff, INI);
    TEST_ASSERT_EQUAL_INT(65534, eff.arq_tcp_base_port);
    TEST_ASSERT_EQUAL_INT(65535, eff.broadcast_tcp_port);
    TEST_ASSERT_EQUAL_UINT(0, eff.ui_port);
    unlink(INI);
}

/* The other integer keys read as strictly as their flags (-f, -H) and the
 * ports: a numeric prefix, a non-number, an empty value and one past an int
 * keep the value before.  iniparser_getint read "3junk" as 3, "abc" and ""
 * as 0, and 4294967326 (30 + 2^32) as 30 where long is 64 bits.  A whole
 * number, hex and negative included, still reads. */
void test_int_keys_refuse_what_is_not_a_whole_number(void)
{
    FILE *f = fopen(TMP, "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs("[main]\n"
          "freedv_verbosity = 3junk\n"
          "hamlib_log_level = abc\n"
          "radio_model = 1049x\n"
          "log_max_mb =\n"
          "[ptt]\n"
          "hamlib_model = 12x\n"
          "[tnc]\n"
          "keepalive_s = 4294967326\n"
          "[beacon]\n"
          "interval_s = 1200s\n"
          "[channel]\n"
          "busy_hang_ms = 0x3e8\n"
          "[hl2]\n"
          "rx_gain_db = -6\n", f);
    fclose(f);

    mercury_config c;
    cfg_set_defaults(&c);
    c.freedv_verbosity = 1;
    c.ptt.hamlib_log_level = 2;
    c.ptt.hamlib_model = 1035;
    const mercury_config before = c;

    TEST_ASSERT_TRUE(cfg_read(&c, TMP));
    TEST_ASSERT_EQUAL_INT(1, c.freedv_verbosity);
    TEST_ASSERT_EQUAL_INT(2, c.ptt.hamlib_log_level);
    TEST_ASSERT_EQUAL_INT(before.ptt.method, c.ptt.method);
    TEST_ASSERT_EQUAL_INT(1035, c.ptt.hamlib_model);
    TEST_ASSERT_EQUAL_INT(before.log_max_mb, c.log_max_mb);
    TEST_ASSERT_EQUAL_INT(before.tnc_keepalive_s, c.tnc_keepalive_s);
    TEST_ASSERT_EQUAL_INT(before.beacon_interval_s, c.beacon_interval_s);
    TEST_ASSERT_EQUAL_INT(1000, c.busy_hang_ms);
    TEST_ASSERT_EQUAL_INT(-6, c.hl2_rx_gain_db);

    /* The startup dump marks the line as not read as written. */
    mercury_config eff;
    cfg_from_file(&eff, TMP);
    static char buf[16384];
    dump_to_buf_as(TMP, &eff, HERMES_LOG_LEVEL_INFO, buf, sizeof buf);
    TEST_ASSERT_NOT_NULL(strstr(buf, "main:freedv_verbosity = 3junk (reads as: 0)"));
    TEST_ASSERT_NOT_NULL(strstr(buf, "tnc:keepalive_s = 4294967326 (reads as: 60)"));
}

/* A write that fails after the open (a full disk) is a failure, not
 * "saved": /dev/full opens for writing and fails every write. */
void test_cfg_write_reports_a_failed_write(void)
{
    if (access("/dev/full", W_OK) != 0)
        TEST_IGNORE_MESSAGE("no /dev/full on this system");
    mercury_config w;
    cfg_set_defaults(&w);
    TEST_ASSERT_FALSE_MESSAGE(cfg_write(&w, "/dev/full"),
        "cfg_write reported success on a full disk");
}

/* A file that cannot be opened is a failure too. */
void test_cfg_write_reports_an_unopenable_path(void)
{
    mercury_config w;
    cfg_set_defaults(&w);
    TEST_ASSERT_FALSE(cfg_write(&w, "/nonexistent-mercury-dir/mercury.ini"));
}

/* The UI's first-start template: every key cfg_write knows, commented out,
 * so it reads as no setting at all, and it never replaces a file. */
void test_cfg_template_lists_every_key_commented_out(void)
{
    unlink(TMP);
    TEST_ASSERT_TRUE(cfg_write_template(TMP));
    char tmp[64];
    snprintf(tmp, sizeof(tmp), "%s.tmp", TMP);
    TEST_ASSERT_NOT_EQUAL(0, access(tmp, F_OK));     /* its scratch file is gone */

    FILE *f = fopen(TMP, "r");
    TEST_ASSERT_NOT_NULL(f);
    char line[4200];
    int keys = 0;
    bool sound = false;
    while (fgets(line, sizeof(line), f)) {
        if (line[0] == '[' || line[0] == '\n') continue;
        TEST_ASSERT_EQUAL_CHAR_MESSAGE(';', line[0], line);
        if (strchr(line, '=')) keys++;
        if (!strncmp(line, "; sound_system = ", 17)) sound = true;
    }
    fclose(f);
    TEST_ASSERT_TRUE(sound);
    TEST_ASSERT_TRUE(keys > 50);

    /* Nothing in it is a setting: what was there before reading stays. */
    mercury_config r;
    cfg_set_defaults(&r);
    r.ui_port = 1;
    TEST_ASSERT_TRUE(cfg_read(&r, TMP));
    TEST_ASSERT_EQUAL_UINT16(1, r.ui_port);
}

void test_cfg_template_never_replaces_a_file(void)
{
    FILE *f = fopen(TMP, "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs("[main]\ncallsign = PU2UIT\n", f);
    fclose(f);
    TEST_ASSERT_FALSE(cfg_write_template(TMP));
    mercury_config r;
    cfg_set_defaults(&r);
    TEST_ASSERT_TRUE(cfg_read(&r, TMP));
    TEST_ASSERT_EQUAL_STRING("PU2UIT", r.callsign);
    TEST_ASSERT_FALSE(cfg_write_template("/nonexistent-mercury-dir/mercury.ini"));
}

/* An over-long callsign is truncated to the ARQ slot (15 chars + NUL). */
void test_callsign_truncates_to_slot_size(void)
{
    FILE *f = fopen(TMP, "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs("[main]\ncallsign = ABCDEFGHIJKLMNOPQRSTUVWXYZ\n", f);
    fclose(f);

    mercury_config r;
    cfg_set_defaults(&r);
    TEST_ASSERT_TRUE(cfg_read(&r, TMP));
    TEST_ASSERT_EQUAL_STRING("ABCDEFGHIJKLMNO", r.callsign);
}

/* -x hl2: the sound-system name, the [hl2] defaults, a round trip, and an
 * out-of-range value keeping the default. */
void test_hl2_settings_roundtrip(void)
{
    TEST_ASSERT_EQUAL_INT(AUDIO_SUBSYSTEM_HL2, cfg_sound_system_parse("hl2"));
    TEST_ASSERT_EQUAL_STRING("hl2", cfg_sound_system_name(AUDIO_SUBSYSTEM_HL2));

    mercury_config w, r;
    cfg_set_defaults(&w);
    TEST_ASSERT_EQUAL_UINT32(0, w.hl2_frequency_hz);       /* unset: never TX */
    TEST_ASSERT_EQUAL_INT(20, w.hl2_rx_gain_db);
    TEST_ASSERT_EQUAL_INT(128, w.hl2_tx_drive);
    TEST_ASSERT_TRUE(w.hl2_pa);

    w.sound_system = AUDIO_SUBSYSTEM_HL2;
    w.hl2_frequency_hz = 14074000;
    w.hl2_rx_gain_db = -6;
    w.hl2_tx_drive = 0;
    w.hl2_pa = false;
    TEST_ASSERT_TRUE(cfg_write(&w, TMP));
    cfg_set_defaults(&r);
    TEST_ASSERT_TRUE(cfg_read(&r, TMP));
    TEST_ASSERT_EQUAL_INT(AUDIO_SUBSYSTEM_HL2, r.sound_system);
    TEST_ASSERT_EQUAL_UINT32(14074000, r.hl2_frequency_hz);
    TEST_ASSERT_EQUAL_INT(-6, r.hl2_rx_gain_db);
    TEST_ASSERT_EQUAL_INT(0, r.hl2_tx_drive);
    TEST_ASSERT_FALSE(r.hl2_pa);

    FILE *f = fopen(TMP, "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs("[hl2]\nrx_gain_db = 99\ntx_drive = 300\n", f);
    fclose(f);
    cfg_set_defaults(&r);
    TEST_ASSERT_TRUE(cfg_read(&r, TMP));
    TEST_ASSERT_EQUAL_INT(20, r.hl2_rx_gain_db);
    TEST_ASSERT_EQUAL_INT(128, r.hl2_tx_drive);
}

/* [beacon] is off by default, round-trips, and a bad value keeps the default. */
void test_beacon_settings_roundtrip(void)
{
    mercury_config w, r;
    cfg_set_defaults(&w);
    TEST_ASSERT_FALSE(w.beacon_enabled);
    TEST_ASSERT_EQUAL_INT(900, w.beacon_interval_s);
    TEST_ASSERT_EQUAL_STRING("", w.beacon_grid);
    TEST_ASSERT_EQUAL_UINT32(0, w.beacon_frequency_hz);
    TEST_ASSERT_EQUAL_STRING("", w.beacon_services);

    w.beacon_enabled = true;
    w.beacon_interval_s = 600;
    snprintf(w.beacon_grid, sizeof(w.beacon_grid), "CM87wj");
    w.beacon_frequency_hz = 7102500;
    snprintf(w.beacon_services, sizeof(w.beacon_services), "rms,p2p");
    TEST_ASSERT_TRUE(cfg_write(&w, TMP));
    cfg_set_defaults(&r);
    TEST_ASSERT_TRUE(cfg_read(&r, TMP));
    TEST_ASSERT_TRUE(r.beacon_enabled);
    TEST_ASSERT_EQUAL_INT(600, r.beacon_interval_s);
    TEST_ASSERT_EQUAL_STRING("CM87wj", r.beacon_grid);
    TEST_ASSERT_EQUAL_UINT32(7102500, r.beacon_frequency_hz);
    TEST_ASSERT_EQUAL_STRING("rms,p2p", r.beacon_services);

    FILE *f = fopen(TMP, "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs("[beacon]\ninterval_s = 30\ngrid = CM8\nfrequency_hz = -1\n", f);
    fclose(f);
    cfg_set_defaults(&r);
    TEST_ASSERT_TRUE(cfg_read(&r, TMP));
    TEST_ASSERT_FALSE(r.beacon_enabled);
    TEST_ASSERT_EQUAL_INT(300, r.beacon_interval_s);      /* the floor, enforced */
    TEST_ASSERT_EQUAL_STRING("", r.beacon_grid);
    TEST_ASSERT_EQUAL_UINT32(0, r.beacon_frequency_hz);

    f = fopen(TMP, "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs("[beacon]\ninterval_s = 99999\n", f);
    fclose(f);
    cfg_set_defaults(&r);
    TEST_ASSERT_TRUE(cfg_read(&r, TMP));
    TEST_ASSERT_EQUAL_INT(14400, r.beacon_interval_s);
}

/* The TRACE log level is opt-in and round-trips through the INI like verbose;
 * trace implies verbose, so a trace-only INI yields verbose=true too. */
void test_trace_roundtrips(void)
{
    mercury_config w, r;
    cfg_set_defaults(&w);
    w.trace = true;
    TEST_ASSERT_TRUE(cfg_write(&w, TMP));

    cfg_set_defaults(&r);
    TEST_ASSERT_TRUE(cfg_read(&r, TMP));
    TEST_ASSERT_TRUE(r.trace);
    TEST_ASSERT_TRUE(r.verbose);
}

/* main:log_utc round-trips through the INI. */
void test_log_utc_roundtrips(void)
{
    mercury_config w, r;
    cfg_set_defaults(&w);
    w.log_utc = true;
    TEST_ASSERT_TRUE(cfg_write(&w, TMP));

    cfg_set_defaults(&r);
    TEST_ASSERT_TRUE(cfg_read(&r, TMP));
    TEST_ASSERT_TRUE(r.log_utc);
}

/* main:log_max_mb round-trips, 0 (no cap) included; out of range keeps the default. */
void test_log_max_mb_roundtrips(void)
{
    mercury_config w, r;
    int values[] = { 0, 5, 20 };
    for (size_t k = 0; k < sizeof values / sizeof values[0]; k++)
    {
        cfg_set_defaults(&w);
        w.log_max_mb = values[k];
        TEST_ASSERT_TRUE(cfg_write(&w, TMP));
        cfg_set_defaults(&r);
        r.log_max_mb = 7;
        TEST_ASSERT_TRUE(cfg_read(&r, TMP));
        TEST_ASSERT_EQUAL_INT(values[k], r.log_max_mb);
    }
    cfg_set_defaults(&w);
    w.log_max_mb = -3;
    TEST_ASSERT_TRUE(cfg_write(&w, TMP));
    cfg_set_defaults(&r);
    TEST_ASSERT_TRUE(cfg_read(&r, TMP));
    TEST_ASSERT_EQUAL_INT(CFG_LOG_MAX_MB_DEFAULT, r.log_max_mb);
}

/* main:log_daily and main:log_keep_days round-trip, 0 (keep all) included;
 * out of range keeps the default. */
void test_log_daily_roundtrips(void)
{
    mercury_config w, r;
    cfg_set_defaults(&w);
    w.log_daily = true;
    w.log_keep_days = 0;
    TEST_ASSERT_TRUE(cfg_write(&w, TMP));
    cfg_set_defaults(&r);
    TEST_ASSERT_TRUE(cfg_read(&r, TMP));
    TEST_ASSERT_TRUE(r.log_daily);
    TEST_ASSERT_EQUAL_INT(0, r.log_keep_days);

    w.log_keep_days = -1;
    TEST_ASSERT_TRUE(cfg_write(&w, TMP));
    cfg_set_defaults(&r);
    TEST_ASSERT_TRUE(cfg_read(&r, TMP));
    TEST_ASSERT_EQUAL_INT(CFG_LOG_KEEP_DAYS_DEFAULT, r.log_keep_days);
}

/* #506/#803: a mistyped [compression] mode is refused with an error, and cfg_read
 * returns false -- once.  It freed the ini dictionary itself, which cfg_read
 * frees again, so the daemon died on "double free detected" instead of
 * printing the message.  Run under ASan/UBSan this is the double free; plain,
 * it is the return value. */
void test_cfg_read_refuses_a_bad_compression_mode(void)
{
    FILE *f = fopen(TMP, "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs("[compression]\nmode = on\n", f);
    fclose(f);
    mercury_config r;
    cfg_set_defaults(&r);
    TEST_ASSERT_FALSE(cfg_read(&r, TMP));
    f = fopen(TMP, "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs("[compression]\nmode = off\n", f);
    fclose(f);
    cfg_set_defaults(&r);
    TEST_ASSERT_EQUAL_STRING("host", r.compression_mode);   /* the host's COMPRESSION decides */
    TEST_ASSERT_TRUE(cfg_read(&r, TMP));
    TEST_ASSERT_EQUAL_STRING("off", r.compression_mode);
    remove(TMP);
}

/* audio:rt_priority: default 0 (off, #481), round-trips 0 to 99, and an
 * out-of-range value keeps what was there. */
void test_rt_priority_roundtrips_and_rejects_out_of_range(void)
{
    mercury_config w, r;
    cfg_set_defaults(&r);
    TEST_ASSERT_EQUAL_INT(0, CFG_RT_PRIORITY_DEFAULT);
    TEST_ASSERT_EQUAL_INT(CFG_RT_PRIORITY_DEFAULT, r.rt_priority);

    int values[] = { 0, 1, 20, 99 };
    for (size_t k = 0; k < sizeof values / sizeof values[0]; k++)
    {
        cfg_set_defaults(&w);
        w.rt_priority = values[k];
        TEST_ASSERT_TRUE(cfg_write(&w, TMP));
        cfg_set_defaults(&r);
        r.rt_priority = 7;
        TEST_ASSERT_TRUE(cfg_read(&r, TMP));
        TEST_ASSERT_EQUAL_INT(values[k], r.rt_priority);
    }

    int bad[] = { -1, 100 };
    for (size_t k = 0; k < sizeof bad / sizeof bad[0]; k++)
    {
        cfg_set_defaults(&w);
        w.rt_priority = bad[k];
        TEST_ASSERT_TRUE(cfg_write(&w, TMP));
        cfg_set_defaults(&r);
        TEST_ASSERT_TRUE(cfg_read(&r, TMP));
        TEST_ASSERT_EQUAL_INT(CFG_RT_PRIORITY_DEFAULT, r.rt_priority);
    }
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_busy_release_level_floor);
    RUN_TEST(test_log_utc_roundtrips);
    RUN_TEST(test_log_max_mb_roundtrips);
    RUN_TEST(test_log_daily_roundtrips);
    RUN_TEST(test_tcp_ports_default_and_roundtrip);
    RUN_TEST(test_config_without_tcp_ports_keeps_the_defaults);
    RUN_TEST(test_tcp_port_range_keeps_the_value_and_the_edges_are_pinned);
    RUN_TEST(test_int_keys_refuse_what_is_not_a_whole_number);
    RUN_TEST(test_cfg_write_reports_a_failed_write);
    RUN_TEST(test_cfg_write_reports_an_unopenable_path);
    RUN_TEST(test_rt_priority_roundtrips_and_rejects_out_of_range);
    RUN_TEST(test_defaults_match_constants);
    RUN_TEST(test_tls_cert_paths_default_to_the_system_locations);
    RUN_TEST(test_bind_address_defaults_to_every_interface_and_roundtrips);
    RUN_TEST(test_tls_settings_roundtrip);
    RUN_TEST(test_config_without_tls_keys_keeps_the_defaults);
    RUN_TEST(test_callsign_defaults_empty_and_roundtrips);
    RUN_TEST(test_callsign_truncates_to_slot_size);
    RUN_TEST(test_cfg_template_lists_every_key_commented_out);
    RUN_TEST(test_cfg_template_never_replaces_a_file);
    RUN_TEST(test_trace_roundtrips);
    RUN_TEST(test_hl2_settings_roundtrip);
    RUN_TEST(test_beacon_settings_roundtrip);
    RUN_TEST(test_arq_tunables_roundtrip);
    RUN_TEST(test_config_without_device_names_reads_as_before);
    RUN_TEST(test_answer_bw500_reads_from_ini);
    RUN_TEST(test_arq_tunables_clamp_rejects_garbage);
    RUN_TEST(test_removed_arq_keys_are_flagged_not_fatal);
    RUN_TEST(test_legacy_radio_config_maps_to_hamlib_ptt);
    RUN_TEST(test_explicit_ptt_method_overrides_legacy_backend);
    RUN_TEST(test_invalid_ptt_method_rejects_config);
    RUN_TEST(test_partial_config_preserves_preselected_ptt_method);
    RUN_TEST(test_legacy_radio_model_zero_maps_to_hermes_shm);
    RUN_TEST(test_serial_rts_alias_still_parses);
    RUN_TEST(test_serial_rts_alias_overrides_serial_options);
    RUN_TEST(test_aioc_serial_config_roundtrips);
    RUN_TEST(test_ptt_defaults_are_rts_noninverted_gpio3);
    RUN_TEST(test_invalid_line_and_invert_are_rejected);
    RUN_TEST(test_config_dump_reports_what_the_file_sets);
    RUN_TEST(test_config_dump_names_what_overrode_the_file);
    RUN_TEST(test_config_dump_says_an_octal_or_hex_number_reads_otherwise);
    RUN_TEST(test_config_dump_names_what_startup_set_beyond_the_file);
    RUN_TEST(test_config_dump_names_an_old_key_once);
    RUN_TEST(test_config_dump_names_each_old_key_once);
    RUN_TEST(test_config_dump_without_a_file_names_only_what_startup_set);
    RUN_TEST(test_config_dump_says_when_it_cannot_name_what_startup_set);
    RUN_TEST(test_ui_port_out_of_range_keeps_the_value_before);
    RUN_TEST(test_config_dump_names_a_key_with_no_section);
    RUN_TEST(test_config_dump_keeps_defaults_at_debug);
    RUN_TEST(test_config_dump_keeps_the_note_on_a_long_value);
    RUN_TEST(test_config_known_keys_cover_the_header);
    RUN_TEST(test_config_written_file_has_no_unknown_keys);
    RUN_TEST(test_gpio_ptt_config_roundtrips);
    RUN_TEST(test_cm108_report_encoding);
    RUN_TEST(test_cfg_read_refuses_a_bad_compression_mode);
    RUN_TEST(test_cm108_linux_device_path_validation);
    return UNITY_END();
}
