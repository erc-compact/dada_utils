/*
 * config.c - configuration and argument parsing for the reader-parallel
 * MPI rewrite. Derived from libdistribute.c (Colin Clark, AEI Hannover,
 * GPL v2.0); ncurses and gain-calibration support removed, window/pool
 * options added.
 */

#include "./include/distribute.h"
#include <getopt.h>
#include <libconfig.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zstd.h>

static int parse_gap_policy(distribution_parameter *dp, const char *name, gap_fill_policy *out);

void logMessage(distribution_parameter *dp, const LOGLEVEL logLevel, const char *msg, ...)
{
    if (dp->out.verbosity <= 2 && logLevel >= debug)
        return;
    if (dp->out.verbosity <= 1 && logLevel >= info)
        return;

    const char *LOGTAGS[] = {"", "ERROR", "WARN", "INFO", "DEBUG"};
    va_list varargs;
    FILE *output = (logLevel <= warn) ? stderr : stdout;

    fprintf(output, "[%s] rank %d: ", LOGTAGS[logLevel], dp->mpi_rank);
    va_start(varargs, msg);
    vfprintf(output, msg, varargs);
    fflush(output);
    va_end(varargs);
}

void assemble_sizes(distribution_parameter *dp)
{
    dp->sizes.spead_pkt_size = 1120;
    dp->sizes.spead_hdr_size = 96;
    dp->sizes.spead_payload_size = 1024;
    if (dp->sizes.n_pkts_per_read == 0)
        dp->sizes.n_pkts_per_read = 8192; /* ~9 MB per read chunk */
    dp->sizes.read_buffer_size = dp->sizes.spead_pkt_size * dp->sizes.n_pkts_per_read;
    if (dp->mk_obs.channel_mode == 0)
    {
        logMessage(dp, info, "Channel mode unknown (no config file?). Assume 4096\n");
        dp->mk_obs.channel_mode = 4096;
        dp->mk_obs.delta_t = dp->mk_obs.channel_mode * 2 * 256;
    }
    dp->sizes.zstd_buffer_size = ZSTD_DStreamOutSize();
    dp->sizes.n_frames_per_feng = 4;
    dp->sizes.payloads_per_frame = dp->sizes.n_chan / dp->sizes.n_frames_per_feng;
    dp->sizes.frame_size = dp->sizes.spead_payload_size * dp->sizes.payloads_per_frame;
    dp->sizes.feng_size = dp->sizes.n_frames_per_feng * dp->sizes.frame_size;
    dp->sizes.ts_size = dp->sizes.feng_size * dp->sizes.n_feng;
    dp->sizes.frames_per_ts = dp->sizes.n_feng * dp->sizes.n_frames_per_feng;

    dp->sizes.dada_hdr_size = 4096;
    dp->sizes.dada_file_size =
        (dp->sizes.dada_hdr_size + dp->sizes.ts_per_dada_file * dp->sizes.ts_size);

    if (dp->sizes.window_files == 0)
        dp->sizes.window_files = 4;
    if (dp->sizes.pool_max_bytes == 0)
        dp->sizes.pool_max_bytes = 1024UL * 1024 * 1024;
    if (dp->sizes.write_chunk == 0)
        dp->sizes.write_chunk = 64UL * 1024 * 1024;
}

int read_metadata_config(char *confname, distribution_parameter *dp)
{
    config_t cfg;
    config_init(&cfg);

    if (!config_read_file(&cfg, confname))
    {
        logMessage(dp, error, "Config file error: %s:%d - %s in:\n\"%s\"\n",
                   config_error_file(&cfg), config_error_line(&cfg), config_error_text(&cfg),
                   confname);
        config_destroy(&cfg);
        return EXIT_FAILURE;
    }

#define REQ_STRING(path, target)                                                                   \
    if (config_lookup_string(&cfg, path, (const char **)&(target)) == CONFIG_FALSE)                \
    {                                                                                              \
        logMessage(dp, error, "Couldn't read %s from the config.\n", path);                        \
        config_destroy(&cfg);                                                                      \
        return EXIT_FAILURE;                                                                       \
    }                                                                                              \
    (target) = strdup(target);

    REQ_STRING("observation.source", dp->mk_obs.source);
    REQ_STRING("observation.ra", dp->mk_obs.ra);
    REQ_STRING("observation.dec", dp->mk_obs.dec);
    REQ_STRING("observation.obs_id", dp->mk_obs.obs_id);
    REQ_STRING("observation.receiver", dp->mk_obs.receiver);

    if (config_lookup_float(&cfg, "observation.synctime", &dp->mk_obs.synctime) == CONFIG_FALSE ||
        config_lookup_float(&cfg, "observation.bandwidth", &dp->mk_obs.bandwidth) == CONFIG_FALSE ||
        config_lookup_float(&cfg, "observation.central_frequency", &dp->mk_obs.cfreq) ==
            CONFIG_FALSE ||
        config_lookup_int(&cfg, "observation.channel_mode", &dp->mk_obs.channel_mode) ==
            CONFIG_FALSE)
    {
        logMessage(dp, error, "Couldn't read synctime/bandwidth/central_frequency/channel_mode.\n");
        config_destroy(&cfg);
        return EXIT_FAILURE;
    }
    if ((dp->mk_obs.channel_mode != 1024) && (dp->mk_obs.channel_mode != 4096) &&
        (dp->mk_obs.channel_mode != 32768))
    {
        logMessage(dp, error, "Unknown channelisation mode (%d != 1k, 4k or 32k)\n",
                   dp->mk_obs.channel_mode);
    }
    int n_chan = 0;
    if (config_lookup_int(&cfg, "observation.nchan_per_bridge", &n_chan) == CONFIG_FALSE)
    {
        logMessage(dp, error, "Couldn't read the number of channels.\n");
        config_destroy(&cfg);
        return EXIT_FAILURE;
    }
    dp->sizes.n_chan = (size_t)n_chan;
    if (dp->sizes.n_chan * 64 != (size_t)dp->mk_obs.channel_mode)
    {
        logMessage(dp, error, "Unexpected number of channels %zu x 64 bridges != %d\n",
                   dp->sizes.n_chan, dp->mk_obs.channel_mode);
    }
    int n_feng = 0;
    if (config_lookup_int(&cfg, "observation.n_feng", &n_feng) == CONFIG_FALSE)
    {
        logMessage(dp, error, "Couldn't read the number of F-engines.\n");
        config_destroy(&cfg);
        return EXIT_FAILURE;
    }
    dp->sizes.n_feng = (size_t)n_feng;

    dp->mk_obs.delta_t = dp->mk_obs.channel_mode * 2 * 256;
    dp->mk_obs.sample_clock_rate = dp->mk_obs.bandwidth * 2;

    if (dp->src_d.file_list_path == NULL)
    {
        const char *file_list = NULL;
        if (config_lookup_string(&cfg, "sourcedata.file_list", &file_list) == CONFIG_TRUE)
            dp->src_d.file_list_path = strdup(file_list);
    }
    if (dp->src_d.source_dir == NULL && dp->src_d.file_list_path == NULL)
    {
        REQ_STRING("sourcedata.source_dir", dp->src_d.source_dir);
    }
    REQ_STRING("sourcedata.tag", dp->src_d.tag);

    if (config_lookup_int(&cfg, "sourcedata.bridge", &dp->src_d.bridge) == CONFIG_FALSE)
        dp->src_d.bridge = -1;
    if (config_lookup_int(&cfg, "sourcedata.max_cnt", &dp->src_d.max_cnt) == CONFIG_FALSE)
        dp->src_d.max_cnt = 300;
    if (config_lookup_int(&cfg, "sourcedata.min_cnt", &dp->src_d.min_cnt) == CONFIG_FALSE)
        dp->src_d.min_cnt = 0;

    double start_timestamp;
    if (config_lookup_float(&cfg, "sourcedata.start_timestamp", &start_timestamp) == CONFIG_FALSE)
        dp->src_d.start_timestamp = UINTMAX_MAX;
    else
        dp->src_d.start_timestamp = (uintmax_t)start_timestamp;

    double end_timestamp;
    if (config_lookup_float(&cfg, "sourcedata.end_timestamp", &end_timestamp) == CONFIG_FALSE)
        dp->src_d.end_timestamp = UINTMAX_MAX;
    else
        dp->src_d.end_timestamp = (uintmax_t)end_timestamp;

    if (dp->dst_d.dest_dir == NULL)
    {
        REQ_STRING("destdata.dest_dir", dp->dst_d.dest_dir);
    }
    REQ_STRING("destdata.tag", dp->dst_d.tag);
    REQ_STRING("destdata.date", dp->dst_d.date);

    if (dp->dst_d.checkpoint_file == NULL &&
        config_lookup_string(&cfg, "destdata.checkpoint_file",
                             (const char **)&dp->dst_d.checkpoint_file) == CONFIG_FALSE)
    {
        logMessage(dp, info, "No checkpoint file.\n");
    }
    else if (dp->dst_d.checkpoint_file != NULL)
    {
        dp->dst_d.checkpoint_file = strdup(dp->dst_d.checkpoint_file);
    }

    int ts_per_dada_file = 0;
    if (config_lookup_int(&cfg, "destdata.timestamp_per_dada_file", &ts_per_dada_file) ==
        CONFIG_FALSE)
    {
        logMessage(dp, error, "Number of timestamps per DADA file not given.\n");
        config_destroy(&cfg);
        return EXIT_FAILURE;
    }
    dp->sizes.ts_per_dada_file = (size_t)ts_per_dada_file;

    // optional tuning parameters for the new code
    int window_files = 0;
    if (config_lookup_int(&cfg, "distribution.window_files", &window_files) == CONFIG_TRUE &&
        dp->sizes.window_files == 0)
        dp->sizes.window_files = (size_t)window_files;
    int pool_max_mb = 0;
    if (config_lookup_int(&cfg, "distribution.pool_max_mb", &pool_max_mb) == CONFIG_TRUE &&
        dp->sizes.pool_max_bytes == 0)
        dp->sizes.pool_max_bytes = (size_t)pool_max_mb * 1024 * 1024;
    int read_chunk_pkts = 0;
    if (config_lookup_int(&cfg, "distribution.packets_per_read", &read_chunk_pkts) ==
            CONFIG_TRUE &&
        dp->sizes.n_pkts_per_read == 0)
        dp->sizes.n_pkts_per_read = (size_t)read_chunk_pkts;
    int write_chunk_mb = 0;
    if (config_lookup_int(&cfg, "distribution.write_chunk_mb", &write_chunk_mb) == CONFIG_TRUE &&
        dp->sizes.write_chunk == 0)
        dp->sizes.write_chunk = (size_t)write_chunk_mb * 1024 * 1024;
    const char *gap_policy_name = NULL;
    if (config_lookup_string(&cfg, "distribution.gap_fill", &gap_policy_name) == CONFIG_TRUE)
    {
        if (parse_gap_policy(dp, gap_policy_name, &dp->dst_d.gap_policy))
        {
            config_destroy(&cfg);
            return EXIT_FAILURE;
        }
    }

    config_destroy(&cfg);
    return 0;
}

static void print_help(char **argv)
{
    printf("Usage: %s -c <file> [options]\n", argv[0]);
    printf("  -a, --analysislevel <level> analyze file\n");
    printf("  -b, --bridge <id>           bridge id\n");
    printf("  -C, --checkpointfile <file> file to write checkpoints to\n");
    printf("  -c, --config <file>         config file (mandatory)\n");
    printf("  -d, --dryrun                do not write DADA files\n");
    printf("  -F, --filelist <file>       newline-separated capture file paths (overrides\n");
    printf("                              the source dir; non-matching lines are ignored)\n");
    printf("  -g, --gapfill <policy>      missing payload fill: random (default), nearest,\n");
    printf("                              pseudo_noise (all deterministic)\n");
    printf("  -i, --inputdir <dir>        input dir\n");
    printf("  -I, --timeindex <index>     start time stamp index\n");
    printf("  -M, --mask                  write a .mask bitmap of real payloads per DADA file\n");
    printf("  -o, --outputdir <dir>       output dir\n");
    printf("  -P, --poolmb <mb>           per-reader overflow pool cap in MiB\n");
    printf("  -q, --noprogress            disable the progress bar\n");
    printf("  -r, --inspect <file>        show information such as time ranges\n");
    printf("  -t, --timestamp <time>      start time stamp\n");
    printf("  -T, --counttimestamp <time> count time stamp in file (requires -r)\n");
    printf("  -v, --verbosity <level>     verbosity level\n");
    printf("  -W, --window <n>            DADA file buffers held in RAM\n");
    printf("  -h, --help                  show this help\n");
}

static int parse_gap_policy(distribution_parameter *dp, const char *name, gap_fill_policy *out)
{
    if (!strcmp(name, "random"))
        *out = GAP_RANDOM;
    else if (!strcmp(name, "nearest"))
        *out = GAP_NEAREST;
    else if (!strcmp(name, "pseudo_noise"))
        *out = GAP_PSEUDO_NOISE;
    else
    {
        logMessage(dp, error, "Unknown gap fill policy '%s' (random, nearest, pseudo_noise)\n",
                   name);
        return -1;
    }
    return 0;
}

int read_arguments(int argc, char *argv[], distribution_parameter *dp)
{
    if (argc < 2)
    {
        print_help(argv);
        return 1;
    }
    char *config_file = NULL;
    char *arg_gap_policy = NULL;
    intmax_t arg_bridge = -1;
    uintmax_t arg_start_timestamp = UINTMAX_MAX;
    uintmax_t arg_ts_to_count = UINTMAX_MAX;
    intmax_t arg_start_time_id = -1;
    dp->src_d.start_time_id = -1;
    dp->src_d.end_time_id = -1;
    dp->src_d.start_timestamp = UINTMAX_MAX;
    dp->src_d.end_timestamp = UINTMAX_MAX;
    dp->out.progress = true;
    dp->dst_d.checkpoint_file = NULL;

    while (1)
    {
        int option_index = 0;
        // clang-format off
        static const struct option long_options[] = {
            {"analysislevel",  required_argument, 0, 'a'},
            {"bridge",         required_argument, 0, 'b'},
            {"checkpointfile", required_argument, 0, 'C'},
            {"config",         required_argument, 0, 'c'},
            {"counttimestamp", required_argument, 0, 'T'},
            {"dryrun",         no_argument,       0, 'd'},
            {"filelist",       required_argument, 0, 'F'},
            {"gapfill",        required_argument, 0, 'g'},
            {"inputdir",       required_argument, 0, 'i'},
            {"timeindex",      required_argument, 0, 'I'},
            {"mask",           no_argument,       0, 'M'},
            {"outputdir",      required_argument, 0, 'o'},
            {"poolmb",         required_argument, 0, 'P'},
            {"noprogress",     no_argument,       0, 'q'},
            {"inspect",        required_argument, 0, 'r'},
            {"timestamp",      required_argument, 0, 't'},
            {"verbosity",      required_argument, 0, 'v'},
            {"window",         required_argument, 0, 'W'},
            {"help",           no_argument,       0, 'h'},
            {0, 0, 0, 0}};
        // clang-format on

        int opt = getopt_long(argc, argv, "a:b:C:c:dF:g:i:I:Mo:P:qr:t:T:v:W:h", long_options,
                              &option_index);
        if (-1 == opt)
            break;

        switch (opt)
        {
        case 'a':
            dp->out.analysis_level = atoi(optarg);
            break;
        case 'b':
            arg_bridge = atoi(optarg);
            break;
        case 'c':
            config_file = strdup(optarg);
            break;
        case 'C':
            dp->dst_d.checkpoint_file = strdup(optarg);
            break;
        case 'd':
            dp->dst_d.dryrun = true;
            break;
        case 'F':
            dp->src_d.file_list_path = strdup(optarg);
            break;
        case 'g':
            arg_gap_policy = optarg;
            break;
        case 'i':
            dp->src_d.source_dir = strdup(optarg);
            break;
        case 'I':
            arg_start_time_id = atoll(optarg);
            break;
        case 'M':
            dp->dst_d.write_mask = true;
            break;
        case 'o':
            dp->dst_d.dest_dir = strdup(optarg);
            break;
        case 'P':
            dp->sizes.pool_max_bytes = (size_t)atoll(optarg) * 1024 * 1024;
            break;
        case 'q':
            dp->out.progress = false;
            break;
        case 'r':
            dp->src_d.filename = strdup(optarg);
            if (dp->out.analysis_level == 0)
                dp->out.analysis_level = 1;
            break;
        case 't':
            arg_start_timestamp = atoll(optarg);
            break;
        case 'T':
            arg_ts_to_count = atoll(optarg);
            break;
        case 'v':
            dp->out.verbosity = atoi(optarg);
            break;
        case 'W':
            dp->sizes.window_files = (size_t)atoll(optarg);
            break;
        case 'h':
        default:
            print_help(argv);
            return 1;
        }
    }

    if (dp->src_d.filename == NULL || config_file != NULL)
    {
        if (config_file == NULL)
        {
            logMessage(dp, error, "A config file is mandatory (-c <file>).\n");
            return 1;
        }
        int res = read_metadata_config(config_file, dp);
        if (res)
            return res;
    }
    // command line arguments override the config file
    if (arg_gap_policy != NULL && parse_gap_policy(dp, arg_gap_policy, &dp->dst_d.gap_policy))
        return -1;
    if (arg_bridge >= 0)
        dp->src_d.bridge = arg_bridge;
    if (dp->src_d.bridge < 0 && dp->src_d.filename == NULL)
    {
        logMessage(dp, error, "Bridge id given neither in config nor as an argument\n");
        return -1;
    }

    if (arg_start_timestamp < UINTMAX_MAX && arg_start_time_id > 0 &&
        arg_start_time_id * (intmax_t)dp->mk_obs.delta_t != (intmax_t)arg_start_timestamp)
    {
        logMessage(dp, error, "The start time stamp is not start time id x delta T\n");
        exit(EXIT_FAILURE);
    }
    if (arg_start_timestamp < UINTMAX_MAX)
        dp->src_d.start_timestamp = arg_start_timestamp;
    if (arg_start_time_id >= 0)
        dp->src_d.start_timestamp = (uintmax_t)arg_start_time_id * dp->mk_obs.delta_t;

    if (arg_ts_to_count < UINTMAX_MAX)
    {
        if (dp->src_d.filename == NULL)
        {
            logMessage(dp, error, "Counting time stamps requires a filename\n");
            exit(EXIT_FAILURE);
        }
        dp->src_d.ts_to_count = arg_ts_to_count;
    }
    else
    {
        dp->src_d.ts_to_count = UINTMAX_MAX;
    }

    if (dp->src_d.start_timestamp != UINTMAX_MAX)
        dp->src_d.start_time_id = dp->src_d.start_timestamp / dp->mk_obs.delta_t;
    if (dp->src_d.end_timestamp != UINTMAX_MAX)
        dp->src_d.end_time_id = dp->src_d.end_timestamp / dp->mk_obs.delta_t;

    dp->src_d.first_start_timestamp = dp->src_d.start_timestamp;

    assemble_sizes(dp);
    return 0;
}
