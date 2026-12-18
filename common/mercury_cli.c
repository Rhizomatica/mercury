/* Mercury CLI argument parser — see mercury_cli.h.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Extracted verbatim from main()'s two-pass getopt so the standalone daemon and
 * the embedded UI apply the exact same options and config-override logic.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>

#include "mercury_cli.h"
#include "mercury_version.h"
#include "freedv_api.h"
#include "modem_mfsk.h"
#include "modem_psk.h"
#include "ldpc_codes.h"
#include "audioio/audioio.h"
#include "radio_io.h"
#include "hermes_log.h"

/* The mode table itself lives in mercury_modes.c. */

static int parse_rx_channel_layout(const char *value)
{
    if (!value)
        return -1;
    if (!strcmp(value, "left") || !strcmp(value, "LEFT"))
        return LEFT;
    if (!strcmp(value, "right") || !strcmp(value, "RIGHT"))
        return RIGHT;
    if (!strcmp(value, "stereo") || !strcmp(value, "STEREO"))
        return STEREO;
    return -1;
}

void mercury_cli_print_usage(const char *prog)
{
    printf("Usage modes: \n");
    printf("%s -m [mode_index] -i [device] -o [device] -x [sound_system] -p [arq_tcp_base_port] -b [broadcast_tcp_port] -f [freedv_verbosity] -H [hamlib_log_level] -k [rx_input_channel] [-P ptt_method] [-A ptt_device] [-G] [-T] [-U ui_port] [-W] [-d]\n", prog);
    printf("%s [-h -l -z -K -Q -V]\n", prog);
    printf("\nOptions:\n");
    printf(" -c [cpu_nr]                Run on CPU [cpu_nr]. Use -1 to disable CPU selection, which is the default.\n");
    printf(" -m [mode_index]            Startup payload mode index shown in \"-l\" output. Used for broadcast and idle/disconnected ARQ decode. Default is 1 (DATAC3)\n");
    printf(" -s [mode_index]            Legacy alias for -m.\n");
    printf(" -f [freedv_verbosity]      FreeDV modem verbosity level (0..3). Default is 0.\n");
    printf(" -H [hamlib_log_level]      Hamlib radio log level (0..6). Default is 0.\n");
    printf(" -k [rx_input_channel]      Capture input channel: left, right, or stereo. Default is left.\n");
    printf(" -i [device]                Radio Capture device id (eg: \"plughw:0,0\").\n");
    printf(" -o [device]                Radio Playback device id (eg: \"plughw:0,0\").\n");
    printf(" -x [sound_system]          Sets the sound system or IO API to use: auto, alsa, pulse, oss, coreaudio, aaudio, dsound, wasapi, hl2, shm, rtp, null, fifo or sock. Default is auto (tries available local backends, e.g. alsa, pulse, oss on Linux; wasapi then dsound on Windows).\n");
    printf("                            null, fifo and sock are developer/test backends; fifo uses raw s32le PCM at 8 kHz via -i/-o paths; sock is a framed, virtual-clock lockstep transport (MERCURY_AUDIO_SOCK=<path>).\n");
    printf("                            rtp exchanges the radio signal with hermes-radio-daemon as RTP multicast: -i <rx group>[,iface] (default 239.255.72.1,lo), -o <tx group> (default 239.255.72.2); PTT travels in the TX stream.\n");
    printf("                            hl2 uses a Hermes-Lite 2 on the network as radio and sound card: -i auto (the first that answers a broadcast) or -i <host>[:port]; set its frequency with -F (or [hl2] in the INI).\n");
    printf(" -F [frequency_hz]          Hermes-Lite 2 (-x hl2) dial frequency in Hz, upper sideband. Without one it receives but never transmits.\n");
    printf(" -p [arq_tcp_base_port]     Sets the ARQ TCP base port (control is base_port, data is base_port + 1). Default is 8300.\n");
    printf(" -b [broadcast_tcp_port]    Sets the broadcast TCP port. Default is 8100.\n");
    printf(" -U [ui_port]               Sets the UI port (WebSocket port). Default is 10000; 0 means the default. Requires -G.\n");
    printf(" -W                         Disable waterfall/spectrum data sent to the UI (used to spare CPU). Requires -G.\n");
    printf(" -G                         Enable UI communication (WebSocket server for mercury-qt). Off by default.\n");
    printf(" -T                         Use WSS (WebSocket Secure/TLS) for UI communication. Requires -G. Default uses plain WS (no TLS).\n");
    printf(" -l                         Lists all modulator/coding modes.\n");
    printf(" -z                         Lists all available sound cards.\n");
    printf(" -v                         Verbose mode. Prints more information during execution.\n");
    printf(" -d                         Trace mode. Logs the raw bytes of every decoded connect frame (implies -v).\n");
    printf(" -L <path>                  Write log to file (TIMING level and above). Windows default: logs\\mercury_engine.log beside mercury.exe.\n");
    printf(" -J                         Use JSONL format for log file (requires -L).\n");
    printf(" -P [ptt_method]            PTT method: none, hamlib, serial, cm108, hermes_shm, or gpio.\n");
    printf(" -R [radio_model]           Sets HAMLIB radio model and selects Hamlib PTT.\n");
    printf(" -A [ptt_device]            PTT serial device or HAMLIB device/ip:port endpoint.\n");
#ifdef HAVE_HERMES_SHM
    printf(" -S                         Select HERMES shared-memory PTT (Linux shorthand for -P hermes_shm).\n");
#else
    printf(" -S                         HERMES shared-memory PTT (Linux-only; unavailable in this build).\n");
#endif
#ifndef _WIN32
    printf(" -C [config_file]           Path to init configuration file (INI format). Default is mercury.ini in the current\n");
    printf("                            directory, else $XDG_CONFIG_HOME/mercury/mercury.ini (~/.config/mercury/mercury.ini),\n");
    printf("                            else /etc/mercury/mercury.ini. A file that is there but cannot be read in full\n");
    printf("                            stops the modem.\n");
#else
    printf(" -C [config_file]           Path to init configuration file (INI format). Default is mercury.ini in the current\n");
    printf("                            directory. A file that is there but cannot be read in full stops the modem.\n");
#endif
    printf(" -K                         List HAMLIB supported radio models.\n");
    printf(" -Q                         Test PTT: key the configured backend for one second, release it, and exit.\n");
    printf(" -N                         Keep running when the sound card or radio fails to start (as the GUI does), so another device can be set from the UI; implied by -G. Default: exit with an error after 13 s.\n");
    printf(" -t                         Test TX mode.\n");
    printf(" -r                         Test RX mode.\n");
    printf(" -V                         Print version information and exit.\n");
    printf(" -h                         Prints this help.\n");
}

/* No -C, and no mercury.ini in the working directory: look where an
 * installed Mercury keeps it.  Run from anywhere else, Mercury used to fall
 * silently back to built-in defaults -- in issue #294 that meant the Pi's
 * 'default' ALSA PCM and an EINVAL (-22) that looked like a driver fault. */
static bool cli_find_config(char *out, size_t n)
{
#ifndef _WIN32
    char cand[2][512];
    int k = 0;
    const char *xdg = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
    if (xdg && xdg[0])
        snprintf(cand[k++], sizeof(cand[0]), "%s/mercury/mercury.ini", xdg);
    else if (home && home[0])
        snprintf(cand[k++], sizeof(cand[0]), "%s/.config/mercury/mercury.ini", home);
    snprintf(cand[k++], sizeof(cand[0]), "/etc/mercury/mercury.ini");
    for (int i = 0; i < k; i++)
        if (access(cand[i], R_OK) == 0) {
            snprintf(out, n, "%s", cand[i]);
            return true;
        }
#else
    (void)out; (void)n;
#endif
    return false;
}

int mercury_cli_parse(int argc, char **argv,
                      const char *default_cfg_path, mercury_cli_t *out)
{
    if (!out)
        return -1;

    const int mode_count = mercury_cli_mode_count();
    const char *optstring = "hc:s:m:f:H:k:li:o:x:p:b:zvtrL:JP:R:U:A:C:SKWGQTVdF:N";

    memset(out, 0, sizeof(*out));
    cfg_set_defaults(&out->cfg);
    out->startup_mode   = FREEDV_MODE_DATAC3;
    out->test_mode      = 0;
    out->cpu_nr         = -1;
    out->log_file_path  = NULL;
    out->log_file_jsonl = false;
    out->action         = MERCURY_CLI_RUN;
    snprintf(out->cfg_path, sizeof(out->cfg_path), "%s",
             (default_cfg_path && default_cfg_path[0]) ? default_cfg_path : "mercury.ini");

    /* First pass: extract -C config path only. */
    int opt;
    bool cli_config = false;
    optind = 1;
    while ((opt = getopt(argc, argv, optstring)) != -1)
    {
        if (opt == 'C' && optarg) {
            snprintf(out->cfg_path, sizeof(out->cfg_path), "%s", optarg);
            cli_config = true;
        }
    }

    bool searched = false;
    if (!cli_config && !strcmp(out->cfg_path, "mercury.ini") &&
        access(out->cfg_path, R_OK) != 0)
    {
#ifndef _WIN32
        searched = true;
#endif
        (void)cli_find_config(out->cfg_path, sizeof(out->cfg_path));
    }

    /* Load config file — fields not overridden by CLI keep these values.
     * A file that is there but cannot be read in full stops the modem (see
     * below): running half-configured opens the wrong sound card or keys the
     * wrong radio.  No file runs on built-in defaults, loudly -- also for -C,
     * since HERMES units pass -C /etc/mercury/mercury.ini and stations
     * without that file have always run that way. */
    bool cfg_error = false;
    if (access(out->cfg_path, R_OK) == 0)
    {
        if (cfg_read(&out->cfg, out->cfg_path)) {
            printf("Loaded configuration from %s\n", out->cfg_path);
            out->cfg_loaded = true;
        } else {
            cfg_error = true;   /* reported once the action is known */
        }
    }
    else if (cli_config)
    {
        fprintf(stderr, "Cannot read configuration %s (%s): running on built-in "
                "defaults.\n", out->cfg_path, strerror(errno));
    }
    else
    {
        fprintf(stderr, "No configuration file found (%s%s): running on built-in "
                "defaults.  Use -C <file> to choose one; mercury.ini.example "
                "lists every setting.\n", out->cfg_path,
                searched ? ", $XDG_CONFIG_HOME or ~/.config/mercury, /etc/mercury" : "");
    }

    /* Device names are meaningful only to the sound system they came from, so
     * remember what the config asked for before the CLI gets a chance to
     * change it. */
    int cfg_sound_system = out->cfg.sound_system;
    bool cli_set_sound_system = false, cli_set_input = false, cli_set_output = false;

    /* Second pass: CLI arguments override config-file values. */
    optind = 1;
    while ((opt = getopt(argc, argv, optstring)) != -1)
    {
        switch (opt)
        {
        case 'U':
            if (optarg)
            {
                char *endptr = NULL;
                long value = strtol(optarg, &endptr, 10);
                if (endptr == optarg || *endptr != '\0' || !cfg_port_ok(value, CFG_PORT_UI))
                {
                    fprintf(stderr, "Invalid UI port '%s'. Valid range is 0..65535, 0 for the default.\n", optarg);
                    return -1;
                }
                out->cfg.ui_port = (uint16_t)value;
            }
            break;
        case 'W':
            out->cfg.waterfall_enabled = false;
            break;
        case 'G':
            out->cfg.ui_enabled = true;
            out->keep_on_audio_fail = true;   /* -G implies -N (#505) */
            break;
        case 'T':
            out->cfg.tls_enabled = true;
            break;
        case 't':
            out->test_mode = 1;
            break;
        case 'r':
            out->test_mode = 2;
            break;
        case 'i':
            if (optarg)
            {
                snprintf(out->cfg.input_device, sizeof(out->cfg.input_device), "%s", optarg);
                out->cfg.input_device_name[0] = '\0';   /* the saved name is another device's */
                cli_set_input = true;
            }
            break;
        case 'o':
            if (optarg)
            {
                snprintf(out->cfg.output_device, sizeof(out->cfg.output_device), "%s", optarg);
                out->cfg.output_device_name[0] = '\0';
                cli_set_output = true;
            }
            break;
        case 'c':
            if (optarg)
                out->cpu_nr = atoi(optarg);
            break;
        case 'f':
            if (optarg)
            {
                char *endptr = NULL;
                long verbosity = strtol(optarg, &endptr, 10);
                if (endptr == optarg || *endptr != '\0' || verbosity < 0 || verbosity > 3)
                {
                    fprintf(stderr, "Invalid FreeDV verbosity '%s'. Valid range is 0..3.\n", optarg);
                    return -1;
                }
                out->cfg.freedv_verbosity = (int)verbosity;
            }
            break;
        case 'H':
            if (optarg)
            {
                char *endptr = NULL;
                long log_level = strtol(optarg, &endptr, 10);
                if (endptr == optarg || *endptr != '\0' || log_level < 0 || log_level > 6)
                {
                    fprintf(stderr, "Invalid Hamlib log level '%s'. Valid range is 0..6.\n", optarg);
                    return -1;
                }
                out->cfg.ptt.hamlib_log_level = (int)log_level;
            }
            break;
        case 'k':
            if (optarg)
            {
                int parsed_layout = parse_rx_channel_layout(optarg);
                if (parsed_layout < 0)
                {
                    fprintf(stderr, "Invalid RX input channel '%s'. Use left, right, or stereo.\n", optarg);
                    return -1;
                }
                out->cfg.capture_channel = parsed_layout;
            }
            break;
        case 'p':
            if (optarg)
            {
                char *endptr = NULL;
                long value = strtol(optarg, &endptr, 10);
                if (endptr == optarg || *endptr != '\0' || !cfg_port_ok(value, CFG_PORT_ARQ_BASE))
                {
                    fprintf(stderr, "Invalid ARQ TCP base port '%s'. Valid range is 1..65534 (the data port is base+1).\n", optarg);
                    return -1;
                }
                out->cfg.arq_tcp_base_port = (int)value;
            }
            break;
        case 'b':
            if (optarg)
            {
                char *endptr = NULL;
                long value = strtol(optarg, &endptr, 10);
                if (endptr == optarg || *endptr != '\0' || !cfg_port_ok(value, CFG_PORT_BROADCAST))
                {
                    fprintf(stderr, "Invalid broadcast TCP port '%s'. Valid range is 1..65535.\n", optarg);
                    return -1;
                }
                out->cfg.broadcast_tcp_port = (int)value;
            }
            break;
        case 'x':
            cli_set_sound_system = true;
            if (!strcmp(optarg, "alsa"))
                out->cfg.sound_system = AUDIO_SUBSYSTEM_ALSA;
            if (!strcmp(optarg, "pulse"))
                out->cfg.sound_system = AUDIO_SUBSYSTEM_PULSE;
            if (!strcmp(optarg, "dsound"))
                out->cfg.sound_system = AUDIO_SUBSYSTEM_DSOUND;
            if (!strcmp(optarg, "wasapi"))
                out->cfg.sound_system = AUDIO_SUBSYSTEM_WASAPI;
            if (!strcmp(optarg, "oss"))
                out->cfg.sound_system = AUDIO_SUBSYSTEM_OSS;
            if (!strcmp(optarg, "coreaudio"))
                out->cfg.sound_system = AUDIO_SUBSYSTEM_COREAUDIO;
            if (!strcmp(optarg, "aaudio"))
                out->cfg.sound_system = AUDIO_SUBSYSTEM_AAUDIO;
            if (!strcmp(optarg, "shm"))
                out->cfg.sound_system = AUDIO_SUBSYSTEM_SHM;
            if (!strcmp(optarg, "null"))
                out->cfg.sound_system = AUDIO_SUBSYSTEM_NULL;
            if (!strcmp(optarg, "fifo"))
                out->cfg.sound_system = AUDIO_SUBSYSTEM_FIFO;
            if (!strcmp(optarg, "sock"))
                out->cfg.sound_system = AUDIO_SUBSYSTEM_SOCK;
            if (!strcmp(optarg, "rtp"))
                out->cfg.sound_system = AUDIO_SUBSYSTEM_RTP;
            if (!strcmp(optarg, "hl2"))
                out->cfg.sound_system = AUDIO_SUBSYSTEM_HL2;
            break;
        case 'F':
            if (optarg)
            {
                char *endptr = NULL;
                long value = strtol(optarg, &endptr, 10);
                if (endptr == optarg || *endptr != '\0' || value < 10000 || value > 38400000)
                {
                    fprintf(stderr, "Invalid frequency '%s' Hz. Valid range is 10000..38400000.\n", optarg);
                    return -1;
                }
                out->cfg.hl2_frequency_hz = (uint32_t)value;
            }
            break;
        case 'z':
            out->action = MERCURY_CLI_LIST_SNDCARDS;
            break;
        case 's':
        case 'm':
            if (optarg)
            {
                char *endptr = NULL;
                long mode_index = strtol(optarg, &endptr, 10);
                if (endptr == optarg || *endptr != '\0' || mode_index < 0 || mode_index >= mode_count)
                {
                    fprintf(stderr, "Invalid mode index '%s'. Use -l to list valid mode indexes (0..%d).\n",
                            optarg, mode_count - 1);
                    return -1;
                }
                out->startup_mode = freedv_modes[(int)mode_index];
            }
            break;
        case 'l':
            out->action = MERCURY_CLI_LIST_MODES;
            break;
        case 'v':
            out->cfg.verbose = true;
            break;
        case 'd':
            out->cfg.trace   = true;
            out->cfg.verbose = true;   /* trace implies verbose */
            break;
        case 'L':
            out->log_file_path = optarg;
            break;
        case 'J':
            out->log_file_jsonl = true;
            break;
        case 'N':
            out->keep_on_audio_fail = true;
            break;
        case 'R':
            if (optarg)
            {
                char *endptr = NULL;
                long parsed_radio_type = strtol(optarg, &endptr, 10);
                if (endptr == optarg || *endptr != '\0' || parsed_radio_type <= 0)
                {
                    fprintf(stderr, "Invalid radio model '%s'. Expected a positive integer HAMLIB model ID (>0).\n", optarg);
                    return -1;
                }
                out->cfg.ptt.method = PTT_METHOD_HAMLIB;
                out->cfg.ptt.hamlib_model = (int)parsed_radio_type;
            }
            break;
        case 'P':
            if (optarg)
            {
                if (!cfg_ptt_config_set_method(&out->cfg.ptt, optarg))
                {
                    fprintf(stderr, "Invalid PTT method '%s'. Use none, hamlib, serial, cm108, hermes_shm, or gpio.\n",
                            optarg);
                    return -1;
                }
#ifndef HAVE_HERMES_SHM
                if (out->cfg.ptt.method == PTT_METHOD_HERMES_SHM)
                {
                    fprintf(stderr, "Error: HERMES shared-memory PTT is unavailable in this build.\n");
                    return -1;
                }
#endif
#ifndef HAVE_LIBGPIOD
                if (out->cfg.ptt.method == PTT_METHOD_GPIO)
                {
                    fprintf(stderr, "Error: GPIO PTT is unavailable in this build (needs libgpiod 2.x, Linux).\n");
                    return -1;
                }
#endif
            }
            break;
        case 'A':
            if (optarg)
                snprintf(out->cfg.ptt.device, sizeof(out->cfg.ptt.device), "%s", optarg);
            break;
        case 'S':
#ifdef HAVE_HERMES_SHM
            out->cfg.ptt.method = PTT_METHOD_HERMES_SHM;
#else
            fprintf(stderr, "Error: -S (HERMES shared memory radio control) is only available on Linux builds.\n");
            return -1;
#endif
            break;
        case 'C':
            /* handled in first pass */
            break;
        case 'K':
            out->action = MERCURY_CLI_LIST_RADIOS;
            break;
        case 'Q':
            out->action = MERCURY_CLI_TEST_PTT;
            break;
        case 'V':
            out->action = MERCURY_CLI_PRINT_VERSION;
            break;
        case 'h':
            out->action = MERCURY_CLI_HELP;
            break;
        default:
            mercury_cli_print_usage(argv[0]);
            return -1;
        }
    }

    /* -h, -V and the listings do not need the configuration, so for them a
     * broken one is only a note; running the modem and testing PTT stop. */
    if (cfg_error)
    {
        if (out->action == MERCURY_CLI_RUN || out->action == MERCURY_CLI_TEST_PTT)
        {
            fprintf(stderr, "Error: configuration %s could not be read (see above).  "
                    "Fix it, or name another one with -C.\n", out->cfg_path);
            return MERCURY_CLI_CONFIG_ERROR;
        }
        fprintf(stderr, "Note: configuration %s could not be read (see above); "
                "the modem will not start until it is fixed.\n", out->cfg_path);
    }

    /* -x selected a different sound system than the config file's, and the
     * matching device was not given on the command line.  A PulseAudio sink
     * name means nothing to OSS, so keeping it guarantees a failed open;
     * fall back to that sound system's default device instead. */
    if (cli_set_sound_system && out->cfg.sound_system != cfg_sound_system)
    {
        if (!cli_set_input && out->cfg.input_device[0])
        {
            printf("Ignoring input_device '%s' from %s: it belongs to sound system '%s', "
                   "not '%s'; using the default device.\n",
                   out->cfg.input_device, out->cfg_path,
                   cfg_sound_system_name(cfg_sound_system),
                   cfg_sound_system_name(out->cfg.sound_system));
            out->cfg.input_device[0] = '\0';
            out->cfg.input_device_name[0] = '\0';
        }
        if (!cli_set_output && out->cfg.output_device[0])
        {
            printf("Ignoring output_device '%s' from %s: it belongs to sound system '%s', "
                   "not '%s'; using the default device.\n",
                   out->cfg.output_device, out->cfg_path,
                   cfg_sound_system_name(cfg_sound_system),
                   cfg_sound_system_name(out->cfg.sound_system));
            out->cfg.output_device[0] = '\0';
            out->cfg.output_device_name[0] = '\0';
        }
    }

    if (out->cfg.ptt.method == PTT_METHOD_HAMLIB && out->cfg.ptt.hamlib_model <= 0)
    {
        fprintf(stderr, "Error: Hamlib PTT requires a positive radio model (-R).\n");
        return -1;
    }

    if (out->cfg.ptt.method == PTT_METHOD_SERIAL && !out->cfg.ptt.device[0])
    {
        fprintf(stderr, "Error: serial_rts PTT requires a device path (-A).\n");
        return -1;
    }

    if (out->action == MERCURY_CLI_TEST_PTT &&
        out->cfg.ptt.method == PTT_METHOD_NONE)
    {
        fprintf(stderr, "Error: -Q requires a configured PTT method (not 'none').\n");
        return -1;
    }

    /* Without a configuration the audio devices are the first thing to go
     * wrong, so say which ones will be opened. */
    if (!out->cfg_loaded && out->action == MERCURY_CLI_RUN)
        fprintf(stderr, "  audio: %s, input '%s', output '%s'\n",
                cfg_sound_system_name(out->cfg.sound_system),
                out->cfg.input_device[0] ? out->cfg.input_device : "default",
                out->cfg.output_device[0] ? out->cfg.output_device : "default");

    return 0;
}

int mercury_cli_run_ptt_test(const mercury_cli_t *cli)
{
    if (!cli || cli->action != MERCURY_CLI_TEST_PTT)
        return -1;

    hermes_log_set_utc(cli->cfg.log_utc || cli->cfg.log_daily);
    bool log_ready = (hermes_log_init(256) == 0);
    if (log_ready)
        hermes_log_set_level(cli->cfg.trace ? HERMES_LOG_LEVEL_TRACE
                            : cli->cfg.verbose ? HERMES_LOG_LEVEL_DEBUG
                                               : HERMES_LOG_LEVEL_INFO);

    printf("Opening configured PTT backend...\n");
    fflush(stdout);
    if (radio_io_init(&cli->cfg.ptt) != 0)
    {
        fprintf(stderr, "PTT test failed: could not open the configured backend.\n");
        radio_io_shutdown();
        if (log_ready)
            hermes_log_shutdown();
        return -1;
    }

    printf("PTT ON for one second...\n");
    fflush(stdout);
    if (radio_io_key_on() != 0)
    {
        fprintf(stderr, "PTT test failed: could not key the transmitter.\n");
        radio_io_shutdown();
        if (log_ready)
            hermes_log_shutdown();
        return -1;
    }

    sleep(1);

    int rc = radio_io_key_off();
    radio_io_shutdown();
    if (log_ready)
        hermes_log_shutdown();
    if (rc != 0)
    {
        fprintf(stderr, "PTT test failed: could not release the transmitter.\n");
        return -1;
    }

    printf("PTT OFF. Test complete.\n");
    return 0;
}

/* -l : open each modulation mode and print its parameters. */
static void list_modulation_modes(int freedv_verbosity, bool verbose)
{
    const int mode_count = mercury_cli_mode_count();
    printf("Available modulation modes:\n");
    for (int i = 0; i < mode_count; i++)
    {
        printf("Mode index: %d\n", i);
        printf("Opening mode %s (%d)\n", freedv_mode_names[i], freedv_modes[i]);

        if (mercury_mode_is_mfsk(freedv_modes[i]) || mercury_mode_is_psk(freedv_modes[i]))
        {
            /* Non-FreeDV backend: ask it the same questions directly. */
            const modem_backend_t *be = mercury_mode_is_psk(freedv_modes[i]) ? &modem_backend_psk : &modem_backend_mfsk;
            void *ctx = be->open(freedv_modes[i]);
            if (ctx == NULL) { printf("Failed to open mode %d\n", freedv_modes[i]); continue; }
            int bits = be->bits_per_frame(ctx);
            int nsam = be->n_tx_samples(ctx);
            int fs   = be->sample_rate(ctx);
            printf("Modem frame size: %d bits\n", bits);
            printf("payload_bytes_per_modem_frame: %d\n", bits / 8 - 2);
            printf("n_tx_modem_samples: %d\n", nsam);
            printf("modem_sample_rate: %d Hz\n", fs);
            if (nsam > 0 && fs > 0)
                printf("payload bitrate: %.0f bit/s\n",
                       (bits / 8 - 2) * 8.0 / ((double)nsam / fs));
            if (be->bandwidth_hz)
                printf("occupied bandwidth: %d Hz\n", be->bandwidth_hz(ctx));
            printf("\n");
            be->close(ctx);
            continue;
        }

        struct freedv *freedv = freedv_open(freedv_modes[i]);
        if (freedv == NULL)
        {
            printf("Failed to open mode %d\n", freedv_modes[i]);
            continue;
        }

        if (freedv_verbosity > 0)
            freedv_set_verbose(freedv, freedv_verbosity);
        else if (verbose)
            freedv_set_verbose(freedv, 2);

        size_t bytes_per_modem_frame = freedv_get_bits_per_modem_frame(freedv) / 8;
        size_t payload_bytes_per_modem_frame = bytes_per_modem_frame - 2; /* 16 bits for CRC */

        printf("Modem frame size: %d bits\n", freedv_get_bits_per_modem_frame(freedv));
        printf("payload_bytes_per_modem_frame: %zu\n", payload_bytes_per_modem_frame);
        printf("n_tx_modem_samples: %d\n", freedv_get_n_tx_modem_samples(freedv));
        printf("freedv_get_n_max_modem_samples: %d\n", freedv_get_n_max_modem_samples(freedv));
        printf("modem_sample_rate: %d Hz\n", freedv_get_modem_sample_rate(freedv));

        /* Payload bitrate and occupied bandwidth: what an operator compares
         * modes on, and checks against their filter and licence.  The
         * bandwidth is the carrier span (carriers x spacing) -- the figure
         * these modes are conventionally quoted at.  A 99%-power measurement
         * runs wider on the narrow modes, where the two outer carriers' skirts
         * hold more than the 1% budget: 187 Hz nominal measures ~265 Hz.  All
         * modes still fit inside an SSB passband either way. */
        {
            int    nsam = freedv_get_n_tx_modem_samples(freedv);
            int    fs   = freedv_get_modem_sample_rate(freedv);
            double bw   = freedv_get_modem_bandwidth_hz(freedv);
            if (nsam > 0 && fs > 0)
                printf("payload bitrate: %.0f bit/s\n",
                       payload_bytes_per_modem_frame * 8.0 / ((double)nsam / fs));
            if (bw > 0)
                printf("occupied bandwidth: %.0f Hz (carrier span)\n", bw);
        }

        if (freedv_modes[i] != FREEDV_MODE_FSK_LDPC && verbose)
            freedv_ofdm_print_info(freedv);
        printf("\n");

        freedv_close(freedv);
    }

    printf("Available LDPC codes:\n");
    ldpc_codes_list();
}

bool mercury_cli_run_info_action(const mercury_cli_t *cli, const char *prog)
{
    if (!cli)
        return false;
    switch (cli->action)
    {
    case MERCURY_CLI_HELP:
        mercury_cli_print_usage(prog);
        return true;
    case MERCURY_CLI_PRINT_VERSION:
        mercury_print_version_banner();
        return true;
    case MERCURY_CLI_LIST_RADIOS:
        radio_io_list_models();
        return true;
    case MERCURY_CLI_LIST_MODES:
        list_modulation_modes(cli->cfg.freedv_verbosity, cli->cfg.verbose);
        return true;
    case MERCURY_CLI_LIST_SNDCARDS:
    {
        int audio_system = cli->cfg.sound_system;
        if (audio_system == -1)
            audio_system = audioio_pick_default_subsystem();
        list_soundcards(audio_system);
        return true;
    }
    case MERCURY_CLI_TEST_PTT:
        /* Executed separately so the daemon can preserve a failure exit code. */
        return false;
    case MERCURY_CLI_RUN:
    default:
        return false;
    }
}
