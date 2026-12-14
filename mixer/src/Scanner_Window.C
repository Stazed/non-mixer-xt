/*******************************************************************************/
/* Copyright (C) 2024- Stazed                                                  */
/*                                                                             */
/* This file is part of Non-Mixer-XT                                           */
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

/*
 * File:   Scanner_Window.C
 * Author: sspresto
 *
 * Created on July 17, 2024, 10:43 PM
 *
 */

#include <list>
#include <unistd.h>     // fork(), execv(), _exit()
#include <sys/wait.h>   // waitpid()
#include <cstdio>       // perror(), stdio.h
#include <csignal>      // kill(), signal.h
#include <cerrno>       // errno(), errno.h
#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Window.H>
#include "../../nonlib/debug.h"
#include "Scanner_Window.H"

// Global cache of all plugins scanned
std::list<Plugin_Info> g_plugin_cache;

#ifdef CLAP_SUPPORT
#include "clap/Clap_Discovery.H"
#endif

#ifdef VST2_SUPPORT
#include "vst2/Vst2_Discovery.H"
#endif

#ifdef VST3_SUPPORT
#include "vst3/VST3_common.H"
#endif

#define SCANNER_BINARY "/nmxt-plugin-scan"

static Fl_Window * g_scanner_window = 0;

static void
window_cb( Fl_Widget *, void * )
{
    // don't allow user to close the window with X box because scan will
    // continue and we lose the modal. Make them use the cancel button.
    return;
}

static void
scanner_timeout( void* )
{
    g_scanner_window->redraw ( );
    g_scanner_window->show ( );

    Fl::repeat_timeout ( 0.03f, &scanner_timeout );
}

extern char *user_config_dir;

static FILE *
open_plugin_cache( const char *mode )
{
    char *path;

    asprintf ( &path, "%s/%s", user_config_dir, PLUGIN_CACHE );

    FILE *fp = fopen ( path, mode );

    free ( path );

    return fp;
}

Scanner_Window::Scanner_Window( ) :
    _box( nullptr ),
    _cancel_button( nullptr ),
    _skip_button( nullptr )
{
    g_scanner_window = new Fl_Window ( 720, 60, "Scanning Plugins" );
    _box = new Fl_Box ( 20, 10, 560, 40, "Scanning" );
    _box->box ( FL_UP_BOX );
    _box->labelsize ( 12 );
    _box->labelfont ( FL_BOLD );
    _box->show ( );
    _skip_button = new Fl_Button ( 590, 10, 50, 40, "Skip" );
    _skip_button->type ( FL_NORMAL_BUTTON );
    _skip_button->labelsize ( 12 );
    _skip_button->labelfont( FL_BOLD );
    _skip_button->color( FL_DARK_BLUE );
    _skip_button->show();
    _cancel_button = new Fl_Button ( 650, 10, 50, 40, "Cancel" );
    _cancel_button->type ( FL_TOGGLE_BUTTON );
    _cancel_button->labelsize ( 12 );
    _cancel_button->labelfont ( FL_BOLD );
    _cancel_button->color ( FL_RED );
    _cancel_button->show ( );

    g_scanner_window->callback ( (Fl_Callback*) window_cb );
    g_scanner_window->end ( );
    g_scanner_window->set_modal ( );
}

Scanner_Window::~Scanner_Window( )
{
}

void
Scanner_Window::close_scanner_window( )
{
    Fl::remove_timeout ( &scanner_timeout );
    g_scanner_window->hide ( );
    delete g_scanner_window;
    g_scanner_window = 0;
}

bool
Scanner_Window::get_all_plugins( )
{
    // if present remove any previous temp cache since we append to it
    remove_temporary_cache ( );

    Fl::add_timeout ( 0.03f, &scanner_timeout );

#ifdef CLAP_SUPPORT
    auto clap_sp = clap_discovery::installedCLAPs ( ); // This to get paths

    for ( const auto &q : clap_sp )
    {
        if ( _box )
        {
            _box->copy_label ( q.u8string ( ).c_str ( ) );
            _box->redraw ( );
            Fl::check ( );
        }

        if( !run_scanner( { "CLAP", q.u8string ( ).c_str ( ) } ) )
        {
            cancel_scanning ( );
            return false;
        }
    }
#endif

#ifdef LADSPA_SUPPORT
    if ( _box )
    {
        _box->copy_label ( "Scanning LADSPA Plugins" );
        _box->redraw ( );
        Fl::check ( );
    }

    if( !run_scanner( { "LADSPA" } ) )
    {
        cancel_scanning ( );
        return false;
    }
#endif

#ifdef LV2_SUPPORT
    if ( _box )
    {
        _box->copy_label ( "Scanning LV2 Plugins" );
        _box->redraw ( );
        Fl::check ( );
    }

    if( !run_scanner( { "LV2" } ) )
    {
        cancel_scanning ( );
        return false;
    }
#endif

#ifdef VST2_SUPPORT
    auto vst2_sp = vst2_discovery::installedVST2s ( ); // This to get paths

    for ( const auto &q : vst2_sp )
    {
        if ( _box )
        {
            _box->copy_label ( q.u8string ( ).c_str ( ) );
            _box->redraw ( );
            Fl::check ( );
        }

        if( !run_scanner( { "VST2", q.u8string ( ).c_str ( ) } ) )
        {
            cancel_scanning ( );
            return false;
        }
    }
#endif

#ifdef VST3_SUPPORT
    auto vst3_sp = nmxt_common::installedVST3s ( ); // This to get paths

    for ( const auto &q : vst3_sp )
    {
        if ( _box )
        {
            _box->copy_label ( q.u8string ( ).c_str ( ) );
            _box->redraw ( );
            Fl::check ( );
        }

        if( !run_scanner( { "VST3", q.u8string ( ).c_str ( ) } ) )
        {
            cancel_scanning ( );
            return false;
        }
    }
#endif

    close_scanner_window ( );

    // Rename temp cache to real cache if we did not cancel
    char *path_temp;
    asprintf ( &path_temp, "%s/%s", user_config_dir, PLUGIN_CACHE_TEMP );

    char *path_real;
    asprintf ( &path_real, "%s/%s", user_config_dir, PLUGIN_CACHE );

    if ( rename ( path_temp, path_real ) )
        WARNING ( "Rename of temporary cache file failed" );

    free ( path_temp );
    free ( path_real );

    return true;
}

bool
Scanner_Window::load_plugin_cache( void )
{
    FILE *fp = open_plugin_cache ( "r" );

    if ( !fp )
    {
        return false;
    }

    g_plugin_cache.clear ( );

    char line[8192];

    while ( fgets ( line, sizeof ( line ), fp ) )
    {
        size_t len = strlen ( line );
        if ( len > 0 && line[len - 1] == '\n' )
            line[len - 1] = '\0';

        char *fields[11];
        int field_count = 0;

        char *p = line;
        fields[field_count++] = p;

        while ( *p && field_count < 11 )
        {
            if ( *p == '|' )
            {
                *p = '\0';
                fields[field_count++] = p + 1;
            }
            ++p;
        }

        if ( field_count != 11 )
            continue;

        char *endptr = NULL;

        unsigned long u_id = strtoul ( fields[2], &endptr, 10 );
        if ( endptr == fields[2] || *endptr != '\0' )
            continue;

        int i_audio_inputs = strtol ( fields[7], &endptr, 10 );
        if ( endptr == fields[7] || *endptr != '\0' )
            continue;

        int i_audio_outputs = strtol ( fields[8], &endptr, 10 );
        if ( endptr == fields[8] || *endptr != '\0' )
            continue;

        int i_midi_inputs = strtol ( fields[9], &endptr, 10 );
        if ( endptr == fields[9] || *endptr != '\0' )
            continue;

        int i_midi_outputs = strtol ( fields[10], &endptr, 10 );
        if ( endptr == fields[10] || *endptr != '\0' )
            continue;

        Plugin_Info pi ( fields[0] );
        pi.s_unique_id = fields[1];
        pi.id = u_id;
        pi.plug_path = fields[3];
        pi.name = fields[4];
        pi.author = fields[5];
        pi.category = fields[6];
        pi.audio_inputs = i_audio_inputs;
        pi.audio_outputs = i_audio_outputs;
        pi.midi_inputs = i_midi_inputs;
        pi.midi_outputs = i_midi_outputs;

        g_plugin_cache.push_back ( pi );
    }

    fclose ( fp );

    if ( g_plugin_cache.empty ( ) )
        return false;

    g_plugin_cache.sort ( );

    return true;
}

void
Scanner_Window::remove_temporary_cache( )
{
    char *path;
    asprintf ( &path, "%s/%s", user_config_dir, PLUGIN_CACHE_TEMP );

    if ( remove ( path ) )
    {
        // most of the time the temp file will be renamed, so fail is expected
        // WARNING("Could not remove plugin_cache_temp file, does not exist");
    }

    free ( path );
}

void
Scanner_Window::cancel_scanning( )
{
    remove_temporary_cache ( );
    close_scanner_window ( );
}

bool
Scanner_Window::run_scanner(const std::vector<std::string> &arguments)
{
    const std::string executable =
        std::string(BINARY_PATH) + SCANNER_BINARY;

    std::vector<char *> argv;
    argv.reserve(arguments.size() + 2);
    argv.push_back(const_cast<char *>(executable.c_str()));
    for (const auto &argument : arguments)
        argv.push_back(const_cast<char *>(argument.c_str()));
    argv.push_back(nullptr);

    const pid_t scanner_pid = fork();
    if (scanner_pid == -1)
    {
        perror("fork");
        return false;
    }

    if (scanner_pid == 0)
    {
        execv(executable.c_str(), argv.data());
        perror("execv");
        _exit(127);
    }
    
    int status = 0;
    bool skipped = false;
    bool canceled = false;

    while (1)
    {
        const pid_t result = waitpid(scanner_pid, &status, WNOHANG);
        if (result == scanner_pid)
            break;
        if (result == -1 && errno != EINTR)
        {
            perror("waitpid");
            return false;
        }

        Fl::check();

        if ( _skip_button->value( ) )
        {
            // gotta reset manually or it will still be set on next plugin
            kill(scanner_pid, SIGTERM);
            _skip_button->value(0);
            skipped = true;
            break;
        }

        if ( _cancel_button->value ( ) )
        {
            kill(scanner_pid, SIGTERM);
            canceled = true;
            break;
        }

        usleep(1500);
    }

    if (skipped || canceled)
    {
        while (waitpid(scanner_pid, &status, 0) == -1 && errno == EINTR)
        {
        }
    }

    if (canceled)
        return false;
    if (skipped)
        return true;

    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}
