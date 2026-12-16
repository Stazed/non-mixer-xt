
/*******************************************************************************/
/* Copyright (C) 2008-2021 Jonathan Moore Liles (as "Non-Mixer")               */
/* Copyright (C) 2021- Stazed                                                  */
/*                                                                             */
/* This file is part of Non-Mixer-XT                                           */
/*                                                                             */
/*                                                                             */
/* This program is free software; you can redistribute it and/or modify it     */
/* under the terms of the GNU General Public License as published by the       */
/* Free Software Foundation; either version 2 of the License, or (at your      */
/* option) any later version.                                                  */
/*                                                                             */
/* This program is distributed in the hope that it will be useful, but WITHOUT */
/* ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or       */
/* FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License for   */
/* more details.                                                               */
/*                                                                             */
/* You should have received a copy of the GNU General Public License along     */
/* with This program; see the file COPYING.  If not,write to the Free Software */
/* Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA 02111-1307, USA.  */
/*******************************************************************************/

#include "const.h"

#include <stdlib.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <getopt.h>
#include <filesystem>

#include <FL/Fl.H>
#include <FL/Fl_Double_Window.H>
#include <FL/Fl_Scroll.H>
#include <FL/Fl_Tooltip.H>
#include <FL/fl_ask.H>
#include <FL/Fl_Shared_Image.H>
#include <FL/Fl_Pack.H>

#include "../../nonlib/Thread.H"
#include "../../nonlib/debug.h"
#include "../../nonlib/Loggable.H"

#include "Mixer.H"
#include "Project.H"

/* for registration */
#include "Module.H"
#include "Gain_Module.H"
#include "Spatializer_Module.H"
#include "Plugin_Module.H"

#ifdef LADSPA_SUPPORT
#include "ladspa/LADSPA_Plugin.H"
#endif
#ifdef LV2_SUPPORT
#include "lv2/LV2_Plugin.H"
#endif
#ifdef CLAP_SUPPORT
#include "clap/CLAP_Plugin.H"
#endif
#ifdef VST2_SUPPORT
#include "vst2/VST2_Plugin.H"
#endif
#ifdef VST3_SUPPORT
#include "vst3/VST3_Plugin.H"
#endif

#include "JACK_Module.H"
#include "Meter_Module.H"
#include "Meter_Indicator_Module.H"
#include "Controller_Module.H"
#include "Mono_Pan_Module.H"
#include "Stereo_Pan_Module.H"
#include "Chain.H"
#include "Mixer_Strip.H"
#include "AUX_Module.H"
#include "NSM.H"
#include "Spatialization_Console.H"
#include "Group.H"

#include <signal.h>
#include <unistd.h>

#include <FL/Fl.H>
#include <FL/Fl_PNG_Image.H>

#if FL_API_VERSION >= 10400
#include <FL/platform.H>
#endif

#ifdef FLTK_SUPPORT
#include "../../FL/themes.H"
#else
#include <FL/x.H>
#endif

#ifdef NTK_EXTENDED
#include <FL/themes.H>
#endif

#define USER_CONFIG_DIR NMXT_CONFIG_DIRECTORY

const double NSM_CHECK_INTERVAL = 0.25f;

const char COPYRIGHT[] = "Copyright (C) 2008-2021 Jonathan Moore Liles (as Non-Mixer)";
const char COPYRIGHT2[] = "Copyright (C) 2021- Stazed (as Non-Mixer-XT)";

char *user_config_dir;
char *clipboard_dir;
Mixer *mixer;
NSM_Client *nsm;

char *instance_name;
std::string project_directory = "";
std::string export_import_strip = "";
std::vector<std::string>remove_custom_data_directories;

#ifdef NMXT_PATCH_SUPPORT
#include <sys/wait.h>   // waitpid
#include <limits.h>     // PATH_MAX
int nmxt_patch_type = 0;  // extern in Project.C, Mixer.C
pid_t nmxt_patch_pid = -1;       // extern in Project.C
#endif

/* Maximum number of audio, aux, control ports*/
const int MAX_PORTS = 100; // extern
const int MINIMUM_WINDOW_WIDTH = 400;   // extern

#include <errno.h>

static int
ensure_dirs( void )
{
    const char *home = getenv ( "HOME" );
    if ( !home || !*home )
    {
        fprintf ( stderr, "Error: HOME environment variable is not set.\n" );
        return 0;
    }

    asprintf ( &user_config_dir, "%s/.config/%s", home, USER_CONFIG_DIR );
    asprintf ( &clipboard_dir, "%s/%s", user_config_dir, "clipboard" );

    int r = mkdir ( user_config_dir, 0700 );
    mkdir ( clipboard_dir, 0700 );

    return r == 0 || errno == EEXIST;
}

#include <signal.h>

static void
cb_main( Fl_Double_Window *, void * )
{
    if ( Fl::event ( ) == FL_SHORTCUT && Fl::event_key ( ) == FL_Escape )
        return;

    mixer->command_quit ( );
}

void
check_nsm( void * v )
{
    nsm->check ( );
    Fl::repeat_timeout ( NSM_CHECK_INTERVAL, check_nsm, v );
}

static volatile int got_sigterm = 0;

void
sigterm_handler( int )
{
    stop_process = true; // if NSM, stop jack process calls
    got_sigterm = 1;
}

void
check_sigterm( void * )
{
    if ( got_sigterm )
    {
        MESSAGE ( "Got SIGTERM, quitting..." );
        mixer->save_window_sizes ( );
        return;
    }
    Fl::repeat_timeout ( 0.1f, check_sigterm );
}

#ifdef NMXT_PATCH_SUPPORT
void stop_nmxt_patch(void)
{
    if (nmxt_patch_pid > 0)
    {
        kill(nmxt_patch_pid, SIGTERM);

        /* Reap child */
        waitpid(nmxt_patch_pid, NULL, 0);

        MESSAGE("Stopped nmxt-patch");

        nmxt_patch_pid = -1;
    }
}
#endif

/*
 Unambiguous abbreviations of long options are converted to long options.
 This is why the short options of -h, -i, -o, -n work as they abbreviate
 'help', 'instance', 'osc-port', 'no-ui'. Instead of the values in the switch
 statement of getopt_long_only which are ?, i, p, u.
*/
void
show_help(const char * argv)
{
    fprintf(stderr, "\nUsage: %s [option] [path_to_project]\n\n", argv);
    fprintf(stderr, "  -h ,     --help \t\t\t display command-line help and exit\n");
    fprintf(stderr, "  -i Name, --instance \t\t\t JACK instance client name\n");
    fprintf(stderr, "  -o Port, --osc-port \t\t\t osc port number\n");
    fprintf(stderr, "  -n ,     --no-ui \t\t\t disable GUI\n");
    fprintf(stderr, "\n");
}

int
main( int argc, char **argv )
{
#if !defined(__GLIBC__)
    debug_set_program_name(argv[0]);
#endif
#ifdef LV2_SUPPORT
    suil_init ( &argc, &argv, SUIL_ARG_NONE );
#endif
    bool no_ui = false;

    fl_display = 0;

    printf ( "%s %s\n", APP_TITLE, VERSION );
    printf ( "%s\n%s\n", COPYRIGHT, COPYRIGHT2 );

    /* Test JACK - check to see if jack is running before we go further.
       We show a fl_message and exit if not.*/
    jack_client_t *test_client;
    if (( test_client = jack_client_open ( "TestJACK", (jack_options_t)0, NULL )) == 0 )
    {
        fl_message("Cannot make a Jack client. Is JACK running?");
        return 0;
    }
    else    // jack is running so close the test client and continue.
    {
        jack_client_close ( test_client );
    }

    Thread::init ( );

    Thread thread ( "UI" );
    thread.set ( );

    ensure_dirs ( );

    if ( !user_config_dir )
    {
        fprintf ( stderr, "Error: cannot create/open user config directory.\n" );
        return 1;
    }

    signal ( SIGTERM, sigterm_handler );
    signal ( SIGHUP, sigterm_handler );
    signal ( SIGINT, sigterm_handler );

    Fl_Tooltip::color ( FL_BLACK );
    Fl_Tooltip::textcolor ( FL_YELLOW );
    Fl_Tooltip::size ( 14 );
    Fl_Tooltip::hoverdelay ( 0.1f );

    LOG_REGISTER_CREATE ( Mixer_Strip );
    LOG_REGISTER_CREATE ( Chain );
    LOG_REGISTER_CREATE ( Plugin_Module );
#ifdef LV2_SUPPORT
    LOG_REGISTER_CREATE ( LV2_Plugin );
#endif
#ifdef CLAP_SUPPORT
    LOG_REGISTER_CREATE ( CLAP_Plugin );
#endif
#ifdef LADSPA_SUPPORT
    LOG_REGISTER_CREATE ( LADSPA_Plugin );
#endif
#ifdef VST2_SUPPORT
    LOG_REGISTER_CREATE ( VST2_Plugin );
#endif
#ifdef VST3_SUPPORT
    LOG_REGISTER_CREATE ( VST3_Plugin );
#endif
    LOG_REGISTER_CREATE ( Gain_Module );
    LOG_REGISTER_CREATE ( Spatializer_Module );
    LOG_REGISTER_CREATE ( Meter_Module );
    LOG_REGISTER_CREATE ( JACK_Module );
    LOG_REGISTER_CREATE ( Mono_Pan_Module );
    LOG_REGISTER_CREATE ( Stereo_Pan_Module );
    LOG_REGISTER_CREATE ( Meter_Indicator_Module );
    LOG_REGISTER_CREATE ( Controller_Module );
    LOG_REGISTER_CREATE ( AUX_Module );
    LOG_REGISTER_CREATE ( Spatialization_Console );
    LOG_REGISTER_CREATE ( Group );

    signal ( SIGPIPE, SIG_IGN );

    const char *osc_port = NULL;

    nsm = new NSM_Client;

    instance_name = strdup ( APP_NAME );
    bool instance_override = false;

    // Unambiguous abbreviations of long options (short options) are converted to long options.
    static struct option long_options[] =
    {                                               // Short options
        { "help", no_argument, 0, '?' },            // -h
        { "instance", required_argument, 0, 'i' },  // -i
        { "osc-port", required_argument, 0, 'p' },  // -o
        { "no-ui", no_argument, 0, 'u' },           // -n
        { 0, 0, 0, 0 }
    };

    int option_index = 0;
    int c = 0;

    while ( ( c = getopt_long_only ( argc, argv, "", long_options, &option_index ) ) != -1 )
    {
        switch ( c )
        {
            case 'p':
                DMESSAGE ( "Using OSC port %s", optarg );
                osc_port = optarg;
                break;
            case 'i':
                DMESSAGE ( "Using OSC port %s", optarg );
                free ( instance_name );
                instance_name = strdup ( optarg );
                instance_override = true;
                break;
            case 'u':
                DMESSAGE ( "Disabling user interface" );
                no_ui = true;
                break;
            case '?':
                show_help(argv[0]);
                exit ( 0 );
                break;
        }
    }

    {
#if 0
        /* There is no need for this - it's the same as 'non-mixer-xt -u' from command line */
        char *name = strdup ( argv[0] );
        char *n = basename ( name );

        if ( !strcmp ( n, "non-mixer-noui" ) )
        {
            DMESSAGE ( "Not running UI: invoked as non-mixer-noui" );
            no_ui = true;
        }

        free ( name );
#endif
        if ( NULL == getenv ( "DISPLAY" ) )
        {
            DMESSAGE ( "Not running UI: $DISPLAY environment variable unset" );
            no_ui = true;
        }
    }

    if ( !no_ui )
    {
        Fl::visual ( FL_DOUBLE | FL_RGB );

        Fl::visible_focus ( 0 );

        fl_register_images ( );
    }

    // "The main thread must call lock() to initialize the threading support in FLTK."
    Fl::lock ( );

    const char *nsm_url = getenv ( "NSM_URL" );

    Fl_Double_Window *main_window;

    {
        Fl_Double_Window *o = main_window = new Fl_Double_Window ( 800, 600, "Non Mixer XT" );
        {
            main_window->xclass ( APP_NAME );

            {
                Fl_Widget *m = mixer = new Mixer ( 0, 0, main_window->w ( ), main_window->h ( ), NULL );
                Fl_Group::current ( )->resizable ( m );
            }
        }
        o->end ( );

        o->size_range ( MINIMUM_WINDOW_WIDTH , mixer->min_h ( ), 0, 0 );

        o->callback ( (Fl_Callback*) cb_main, main_window );

        if ( !no_ui && !nsm_url )
        {
            o->show ( );
        }

    }

    // This unlock will freeze child locks in FLTK at least... It seemed to be needed for NTK???
    // But docs say this is only for unlocking child locks not the main lock used above for initializing.
    // Fl::unlock();

    mixer->init_osc ( osc_port );

    if ( nsm_url )
    {
        if ( !nsm->init ( nsm_url ) )
        {
            if ( instance_override )
                WARNING ( "--instance option is not available when running under session management, ignoring." );

            if ( optind < argc )
                WARNING ( "Loading files from the command-line is incompatible with session management, ignoring." );

            nsm->announce ( APP_NAME, ":optional-gui:switch:dirty:", argv[0] );

            /* if ( ! no_ui ) */
            /* { */
            // poll so we can keep OSC handlers running in the GUI thread and avoid extra sync
            Fl::add_timeout ( NSM_CHECK_INTERVAL, check_nsm, NULL );
            /* } */
        }
    }
    else
    {
#ifdef NMXT_PATCH_SUPPORT
        // Check if .config/non-mixer-xt/nmxtpatch or nmxtfilter file exists.
        // If one exists then the user wants jack connections to be saved by nmxt-patch
        // in the project directory, under connections. This is invalid for NSM session use
        char filepath[PATH_MAX];

        snprintf(filepath, sizeof(filepath),
                 "%s/%s",
                 user_config_dir,
                 "nmxtfilter");
        
        if (file_exists(filepath))
        {
            nmxt_patch_type = 2;
            MESSAGE("nmxtfilter file found. NMXT connections will be saved in project.");
        }
        else
        {
            snprintf(filepath, sizeof(filepath),
                     "%s/%s",
                     user_config_dir,
                     "nmxtpatch");

            if (file_exists(filepath))
            {
                nmxt_patch_type = 1;
                MESSAGE("nmxtpatch file found. All connections will be saved in project.");
            }
        }
#endif
        if ( optind < argc )
        {
            MESSAGE ( "Loading \"%s\"", argv[optind] );

            if ( !mixer->command_load ( argv[optind] ) )
            {
                fl_alert ( "Error opening project specified on commandline" );
            }
        }
    }

    Fl::add_timeout ( 0.1f, check_sigterm );
    Fl::dnd_text_ops ( 0 );

#ifdef FLTK_SUPPORT
    fl_register_themes ( USER_CONFIG_DIR );
#endif

#ifdef NTK_EXTENDED
    ntk_register_themes(USER_CONFIG_DIR);
#endif

    if ( !no_ui && !nsm_url )
    {
        DMESSAGE ( "Running UI..." );

        Fl::run ( );
    }
    else
    {
        while ( !got_sigterm )
        {
            Fl::wait ( 2147483.648 ); /* magic number means forever */
        }
    }

    delete main_window;
    main_window = NULL;

    /* Delete clipboard contents because if the strip contains custom data then it will accumulate */
    if (clipboard_dir && *clipboard_dir != '\0')
    {
        std::error_code ec;
        std::filesystem::remove_all(
            std::filesystem::path{clipboard_dir},
            ec
        );

        if (ec)
        {
            const std::string message = ec.message();
            WARNING("Could not remove clipboard directory: %s "
                 "(code %d, category %s)\n",
                 message.c_str(),
                 ec.value(),
                 ec.category().name());
        }
    }

#ifdef NMXT_PATCH_SUPPORT
    if(nmxt_patch_type)
        stop_nmxt_patch();
#endif

    MESSAGE ( "Your fun is over" );
}
