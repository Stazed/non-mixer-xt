/*******************************************************************************/
/* Copyright (C) 2008-2020 Jonathan Moore Liles (as "Non-Session-Manager")     */
/* Copyright (C) 2020-2025 Nils Hilbricht (as "New-Session-Manager")           */
/* Copyright (C) 2026- Stazed                                                  */
/*                                                                             */
/* This file is part of Non-Mixer-XT                                           */
/*                                                                             */
/* New-Session-Manager is free software: you can redistribute it and/or modify */
/* it under the terms of the GNU General Public License as published by        */
/* the Free Software Foundation, either version 3 of the License, or           */
/* (at your option) any later version.                                         */
/*                                                                             */
/* New-Session-Manager is distributed in the hope that it will be useful,      */
/* but WITHOUT ANY WARRANTY; without even the implied warranty of              */
/* MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the                */
/* GNU General Public License for more details.                                */
/*                                                                             */
/* You should have received a copy of the GNU General Public License           */
/* along with New-Session-Manager. If not, see <https://www.gnu.org/licenses/>.*/
/*******************************************************************************/

/* nmxt-patch.C

   This program is just like ASSPatch, except that it works with Jack ports (audio and MIDI).
*/

#ifdef NMXT_PATCH_SUPPORT

#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wunused-result"

#include <cstring>
#include <sys/stat.h>
#include <unistd.h>
#include <cstdio>
#include <cstdlib>
#include <csignal>
#include <getopt.h>
#include <sys/types.h>
#include <sys/time.h>
#include <cerrno>
#include <jack/jack.h>
#include <lo/lo.h>
#include <jack/ringbuffer.h>

#include <algorithm>
#include <list>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

/* Custom deleters for the C resources used below */
struct jack_client_deleter
{
    void operator()( jack_client_t *c ) const { jack_client_close( c ); }
};

struct jack_ringbuffer_deleter
{
    void operator()( jack_ringbuffer_t *rb ) const { jack_ringbuffer_free( rb ); }
};

struct jack_free_deleter
{
    // for the NULL-terminated arrays from jack_get_ports() and jack_port_get_all_connections()
    void operator()( const char **p ) const { jack_free( p ); }
};

struct file_deleter
{
    void operator()( FILE *f ) const { fclose( f ); }
};

struct free_deleter
{
    void operator()( void *p ) const { free( p ); }
};

struct lo_address_deleter
{
    void operator()( lo_address a ) const { lo_address_free( a ); }
};

using jack_ports_ptr = std::unique_ptr<const char *, jack_free_deleter>;
using file_ptr       = std::unique_ptr<FILE, file_deleter>;
using malloc_string  = std::unique_ptr<char, free_deleter>;
using lo_address_ptr = std::unique_ptr<std::remove_pointer_t<lo_address>, lo_address_deleter>;

int client_active = 0;

// Declared before /client/ on purpose: globals are destroyed in reverse order, so on any exit()
// path the jack client is closed (stopping the callback thread) before the ring buffer is freed.
static std::unique_ptr<jack_ringbuffer_t, jack_ringbuffer_deleter> port_ringbuffer;

std::unique_ptr<jack_client_t, jack_client_deleter> client;
lo_server losrv;
lo_address nsm_addr;
int nsm_is_active;
std::string project_file;
int REAL_JACK_PORT_NAME_SIZE; //defined after jack client activated
static const char *save_client_filter = nullptr;

#undef VERSION
#define APP_TITLE "MNXTPatch"
#define VERSION "1.0.0"

struct patch_record {
    struct {
        std::string client;
        std::string port;
    } src , dst;
    int active = 0;
    // true if patch has already been activated (by us)
};

/* Wire format of a message in the port ring buffer:
   this header, followed by the NUL-terminated port name. */
struct port_notification_header {
    int len;
    int reg;
};

struct port_notification_record {
    int len;
    int reg;
    // true if registered, false if unregistered
    std::string port;
};

static std::vector<std::string> known_ports;
static std::list<patch_record> patch_list;

/**
 * Pretty-print patch relationship of /pr/
 */
void
print_patch ( const patch_record *pr, int mode )
{
    printf( "[nmxt-patch] %s from '%s:%s' to '%s:%s'\n", mode ? ">>" : "::",
            pr->src.client.c_str(), pr->src.port.c_str(),
            pr->dst.client.c_str(), pr->dst.port.c_str() );
}

void
enqueue ( const patch_record &p )
{
    patch_list.push_front( p );
}

void
enqueue_port ( std::vector<std::string> &q, const char *port )
{
    q.emplace_back( port );
}

void enqueue_known_port ( const char *port )
{
    enqueue_port( known_ports, port );
}

/**
 * Find a jack port in our own data structure (and not in the jack graph)
 */
const char * find_known_port ( const std::string &port )
{
    for ( const auto &pr : known_ports )
        if ( port == pr )
            return pr.c_str();

    return nullptr;
}

/**
 * Convert a symbolic string of a jack connection into actual data struct patch_record
 * Argument example:
 * "PulseAudio JACK Sink:front-left                |> system:playback_1"
 */
int
process_patch ( const char *patch )
{
    patch_record pr;
    char leftc_buf[256];
    char leftp_buf[256];
    char rightc_buf[256];
    char rightp_buf[256];
    std::string leftc;
    std::string leftp;
    std::string rightc;
    std::string rightp;
    char dir[2];
    int retval;

    retval = sscanf(
        patch,
        " %255[^:]:%255[^|] |%1[<>|] %255[^:]:%255[^\n]",
        leftc_buf,
        leftp_buf,
        dir,
        rightc_buf,
        rightp_buf
    );

    if (retval == EOF)
        return -1;

    if (retval != 5)
        return 0;

    /* trim trailing whitespace from leftp */
    for (int j = static_cast<int>( strlen(leftp_buf) ) - 1; j >= 0; --j)
    {
        if (leftp_buf[j] == ' ' || leftp_buf[j] == '\t')
            leftp_buf[j] = '\0';
        else
            break;
    }

    leftc  = leftc_buf;
    leftp  = leftp_buf;
    rightc = rightc_buf;
    rightp = rightp_buf;

    switch (*dir)
    {
        case '<':
            pr.src.client = rightc;
            pr.src.port   = rightp;
            pr.dst.client = leftc;
            pr.dst.port   = leftp;
            pr.active = 0;
            enqueue(pr);
            break;

        case '>':
            pr.src.client = leftc;
            pr.src.port   = leftp;
            pr.dst.client = rightc;
            pr.dst.port   = rightp;
            pr.active = 0;
            enqueue(pr);
            break;

        case '|':
            pr.src.client = rightc;
            pr.src.port   = rightp;
            pr.dst.client = leftc;
            pr.dst.port   = leftp;

            pr.active = 0;
            enqueue(pr);

            pr.src.client = leftc;
            pr.src.port   = leftp;
            pr.dst.client = rightc;
            pr.dst.port   = rightp;

            pr.active = 0;
            enqueue(pr);
            break;

        default:
            // fprintf( stderr, "[nmxt-patch] Invalid token '|%s' at line %i of %s!", dir, i, file );
            // print_patch( &pr, 1 ); //very verbose
            return 0;
    }

    return 1;
}

void
clear_all_patches ( )
{
    patch_list.clear();
}

/**
 * Crudely parse configuration file named by /file/ using fscanf
 */
int
read_config ( const char *file )
{
    printf( "[nmxt-patch] Reading connections from file %s \n", file);

    file_ptr fp;
    int i = 0;

    fp.reset( fopen( file, "r" ) );
    if ( ! fp )
        return 0;

    clear_all_patches();

    while ( !feof( fp.get() ) && !ferror( fp.get() ) )
    {
        int retval = 0;
        unsigned int k;
        std::string buf; // holds exactly the characters read so far, so it is always terminated
        char c;

        i++;

        for ( k = 0; k < static_cast<unsigned int>( BUFSIZ ) - 1; k++ )
        {
            retval = fread( &c, 1, 1, fp.get() );

            if ( retval != 1 )
                break;

            buf.push_back( c );

            if ( c == '\n' )
            {
                if ( k == 0 )
                    continue;
                else
                    break;
            }
        }

        if ( retval == 0 )
            break;

        retval = process_patch( buf.c_str() );

        if ( retval < 0 )
            break;

        if ( retval == 0 )
        {
            printf( "[nmxt-patch] bad line %i.\n", i );
            continue;
        }
    }

    return 1;
}

/** A connection attempt will only be made when a JACK port registers itself and we receive
 * the jack callback, and once on startup.
 * There is no periodic check if a previously saved connection is still alive (by design!).
 *
 * returns 0 if connection failed, true if succeeded. Already connected
 * is not considered failure */
void
connect_path ( patch_record *pr )
{
    int r = 0;

    if (REAL_JACK_PORT_NAME_SIZE == 0)
        return;

    std::string srcport = pr->src.client + ":" + pr->src.port;
    std::string dstport = pr->dst.client + ":" + pr->dst.port;

    // The C version used snprintf() into REAL_JACK_PORT_NAME_SIZE byte buffers, which truncates
    // to size - 1 characters. Keep exactly that behavior.
    srcport.resize( std::min( srcport.size(), static_cast<size_t>( REAL_JACK_PORT_NAME_SIZE ) - 1 ) );
    dstport.resize( std::min( dstport.size(), static_cast<size_t>( REAL_JACK_PORT_NAME_SIZE ) - 1 ) );

    if (pr->active)
        return;

    if ( ! ( find_known_port( srcport ) && find_known_port( dstport ) ) )
    {
        /*
         * Since we only connect KNOWN TO US ports a connection will not be made on startup /
         * file load, even if both jack ports are actually present in JACK.
         * This is because we have not parsed both ports yet.
         * The true connection attempt will be made only when the second port of the pair was
         * parsed.
         *
         * We just skip the first attempt, even though JACK will not complain and do nothing
         * wrong.
         *
         * The log message below is misleading for users, because nothing is wrong, and should only
         * be used during development.
         *
         * That also means that we do not detect actually missing ports.
         */
        //printf( "[nmxt-patch] Not attempting connection because one of the ports is missing: %s %s\n", srcport.c_str(), dstport.c_str() );
        return;
    }

    // printf( "[nmxt-patch] Connecting %s |> %s\n", srcport.c_str(), dstport.c_str() );
    r = jack_connect( client.get(), srcport.c_str(), dstport.c_str() );

    //print_patch( pr, r ); //very verbose

    if ( r == 0 || r == EEXIST )
        pr->active = 1;
    else
    {
        pr->active = 0;
        printf( "[nmxt-patch] Error is %i\n", r );
    }
}

void
do_for_matching_patches ( const char *portname, void (*func)( patch_record * ) )
{
    char client[512] = ""; //Linux jack limit is 64
    char port[512] = "";   //linux jack limit is 256

    sscanf( portname, "%511[^:]:%511[^\n]", client, port );

    for ( auto &pr : patch_list )
    {
        if ( ( client == pr.src.client && port == pr.src.port ) ||
             ( client == pr.dst.client && port == pr.dst.port ) )
        {
            func( &pr );
        }
    }
}

void
inactivate_path ( patch_record *pr )
{
    pr->active = 0;
}

void
inactivate_patch ( const char *portname )
{
    do_for_matching_patches( portname, inactivate_path );
}

void
activate_patch ( const char *portname )
{
    do_for_matching_patches( portname, connect_path );
}

void remove_known_port ( const char *port )
{
    // remove it from the list of known ports
    {
        auto it = std::find( known_ports.begin(), known_ports.end(), port );

        if ( it != known_ports.end() )
            known_ports.erase( it );
    }

    // now mark all patches including this port as inactive
    inactivate_patch ( port );
}

/**
 * Called for every new port, which includes restored-from-file ports on startup.
 * It will try to activate a restored connection for every single port, thus doing an attempt
 * twice: Once for the source-port and then for the destination-port.
 */
void
handle_new_port ( const char *portname )
{
    enqueue_known_port( portname );

    //Verbose output that a new port was detected during runtime
    //printf( "[nmxt-patch] New endpoint '%s' registered.\n", portname );

    /* this is a new port */
    activate_patch( portname );
}

void
register_prexisting_ports ( void )
{
    const char **port;
    jack_ports_ptr ports( jack_get_ports( client.get(), nullptr, nullptr, 0 ) );

    if ( ! ports )
        return;

    for ( port = ports.get(); *port; port++ )
    {
        handle_new_port( *port );
    }
}

static int
connection_matches_client_filter( const char *src_port,
                                  const char *dst_port )
{
    if ( !save_client_filter || !*save_client_filter )
        return 1;

    char src_client[512];
    char dst_client[512];

    if ( sscanf( src_port, "%511[^:]", src_client ) != 1 )
        return 0;

    if ( sscanf( dst_port, "%511[^:]", dst_client ) != 1 )
        return 0;

    //printf("src_client = %s : dst_client = %s\n", src_client, dst_client);

    return strstr( src_client, save_client_filter ) != nullptr ||
           strstr( dst_client, save_client_filter ) != nullptr;
}

/**
 * Format one line of the save file, the equivalent of "%-40s |> %s\n".
 * This replaces the code that used to be replicated twice in snapshot().
 */
static std::string
connection_string ( const std::string &src_client_port, const std::string &dst_client_port )
{
    std::string s = src_client_port;

    if ( s.size() < 40 )
        s.append( 40 - s.size(), ' ' );

    s += " |> ";
    s += dst_client_port;
    s += "\n";

    return s;
}

/**
 * Save all current connections to a file.
 *
 * Strategy:
 * If there are no jack ports at all don't do anything. Else:
 *
 * Remember all currently known connections where one, or both, ports are missing from the jack graph.
 * We consider these temporarily gone by accident.
 *
 * Clear the current save file.
 *
 * For each currently existing jack output port save all of it's connections.
 * Save all these port-pairs in an empty file. Ports without connections are not saved.
 **
 */
void
snapshot ( const char *file )
{
    file_ptr fp;
    const char **port;
    jack_ports_ptr ports( jack_get_ports( client.get(), nullptr, nullptr, JackPortIsOutput ) );

    if ( ! ports )
        return;

    fp.reset( fopen( file, "w" ) );
    if ( ! fp )
    {
        fprintf( stderr, "[nmxt-patch] Error opening snapshot file for writing\n" );
        return;
    }

    //Prepare a temporary table where all connection strings are held until the file is written at the bottom of this function.
    //We first add all connections that are temporarily out of order (see below) and then all currently existing connections.
    std::vector<std::string> table;

    //Before we forget the current state find all connections that we have in memory but where
    //one or both ports are currently missing in the jack graph.
    //We don't want to lose connections that are just temporarily not present.
    while ( !patch_list.empty() )
    {
        //A patch is one connection between a source and a destination.
        //If an actual jack port source is connected to more than one destinations it will appear as it's own "patch" in this list.

        //We only need to consider 1:1 point connections in this loop.
        //Traverse the list, taking ownership of the first record (destroyed at the end of each iteration)
        patch_record pr = std::move( patch_list.front() );
        patch_list.pop_front();

        int remember_this_connection = 0;

        std::string src_client_port = pr.src.client + ":" + pr.src.port;
        std::string dst_client_port = pr.dst.client + ":" + pr.dst.port;

        jack_port_t *jp_t_src;
        jp_t_src = jack_port_by_name( client.get(), src_client_port.c_str() ); //client is our own nmxtpatch-jack-client.

        if ( ! jp_t_src ) {
            //The port does not exist anymore. We need to remember it!
            //It doesn't matter if the destination port still exists, the file-writing below will only consider ports that are currently present and connected.
            //printf("[nmxt-patch] We remember source %s but it does not exist anymore. Making sure it will not be forgotten.\n", src_client_port.c_str());
            remember_this_connection = 1;
        }
        else {
            //The source port does still exist, but is it's connection still alive?
            //Do not use jack_port_get_all_connections, we want to know if a specific destination is still there.
            jack_port_t *jp_t_dst;
            jp_t_dst = jack_port_by_name( client.get(), dst_client_port.c_str() ); //client is our own nmxtpatch-jack-client.

            if ( ! jp_t_dst ) {
                //The port does not exist anymore. We need to remember it!
                //It doesn't matter if the destination port still exists, the file-writing below will only consider ports that are currently present and connected.
                //printf("[nmxt-patch] We remember destination %s but it does not exist anymore. Making sure it will not be forgotten.\n", dst_client_port.c_str());
                remember_this_connection = 1;
            }
        }

        if ( remember_this_connection ) {
            //const char * pport = src_client_port;
            //const char * pclient = dst_client_port;

            //prepare the magic string that is the step before creating a struct from with process_patch
            //port is source client:port and connection is the destination one.
            std::string s = connection_string( src_client_port, dst_client_port );

            table.push_back( std::move( s ) );
            // process_patch( s ); infinite loop! But we still need to keep these patch_records! See below

            // Verbose output that an individual connection was saved.
            //printf( "[nmxt-patch] Remember ++ %s |> %s\n", src_client_port.c_str(), dst_client_port.c_str() );
        }
    }

    clear_all_patches(); //Tabula Rasa.

    //We just removed the patch_records we wanted to remember.
    //The table currently holds only the remembered records.
    for ( const auto &record : table )
    {
        process_patch ( record.c_str() );
    }

    for ( port = ports.get(); *port; port++ )
    {
        // port is a full client:port jack name, not only the port.
        jack_port_t *p;
        p = jack_port_by_name( client.get(), *port );

        const char **connection;
        jack_ports_ptr connections( jack_port_get_all_connections( client.get(), p ) );

        if ( ! connections )
            continue;

        for ( connection = connections.get(); *connection; connection++ )
        {
            if ( !connection_matches_client_filter( *port,
                                                    *connection ) )
            {
                continue;
            }

            //prepare the magic string that is the step before creating a struct from with process_patch
            //port is source client:port and connection is the destination one.
            std::string s = connection_string( *port, *connection );

            process_patch( s.c_str() );
            table.push_back( std::move( s ) );

            // Verbose output that an individual connection was saved.
            //printf( "[nmxt-patch] ++ %s |> %s\n", *port, *connection );
        }
    }

    std::sort( table.begin(), table.end() );

    for ( const auto &line : table )
    {
        fprintf( fp.get(), "%s", line.c_str() );
    }
}

static volatile std::sig_atomic_t die_now = 0;

void
signal_handler ( int x )
{
    printf("[nmxt-patch] Handle signal %d\n", x);
    die_now = 1;
}

void
die ( void )
{
    if ( client_active )
        jack_deactivate( client.get() );

    printf( "[nmxt-patch] Closing jack client\n" );

    client.reset(); // the deleter calls jack_client_close()

    exit( 0 );
}

/** set_traps
 *
 * Handle signals
 */
void
set_traps ( void )
{
    signal( SIGHUP, signal_handler );
    signal( SIGINT, signal_handler );
    signal( SIGTERM, signal_handler );
}

/****************/
/* OSC HANDLERS */
/****************/

int
osc_announce_error ( const char *path, const char *types, lo_arg **argv, int argc, lo_message msg, void *user_data )
{
    if ( strcmp( types, "sis" ) )
        return -1;

    if ( argc < 3 )
        return -1;

    if ( strcmp( "/nsm/server/announce", &argv[0]->s ) )
        return -1;

    printf( "[nmxt-patch] Failed to register with NSM: %s\n", &argv[2]->s );

    nsm_is_active = 0;

    return 0;
}

int
osc_announce_reply ( const char *path, const char *types, lo_arg **argv, int argc, lo_message msg, void *user_data )
{
    if ( argc < 2 )
        return -1;

    if ( strcmp( "/nsm/server/announce", &argv[0]->s ) )
        return -1;

    printf( "[nmxt-patch] Successfully registered. NSM says: %s\n", &argv[1]->s );

    nsm_is_active = 1;

    malloc_string url( lo_address_get_url( lo_message_get_source( msg ) ) );
    nsm_addr = lo_address_new_from_url( url.get() );

    return 0;
}

int
osc_save ( const char *path, const char *types, lo_arg **argv, int argc, lo_message msg, void *user_data )
{
    snapshot( project_file.c_str() );

    lo_send_from( nsm_addr, losrv, LO_TT_IMMEDIATE, "/reply", "ss", path, "OK" );

    return 0;
}

void
maybe_activate_jack_client ( void )
{
    if ( ! client_active )
    {
        REAL_JACK_PORT_NAME_SIZE = jack_port_name_size(); //global. This is client+port+1. 64 + 256 + 1 = 321 on Linux.
        jack_activate( client.get() );
        client_active = 1;
    }
}

int
osc_open ( const char *path, const char *types, lo_arg **argv, int argc, lo_message msg, void *user_data )
{
    const char *new_path = &argv[0]->s;
    //const char *display_name = &argv[1]->s;

    std::string new_filename = std::string( new_path ) + ".nmxt-patch";

    struct stat st;

    if ( 0 == stat( new_filename.c_str(), &st ) )
    {
        if ( read_config( new_filename.c_str() ) )
        {
            /* wipe_ports(); */
            /* check_for_new_ports(); */
            maybe_activate_jack_client();
            register_prexisting_ports();
        }
        else
        {
            lo_send_from( nsm_addr, losrv, LO_TT_IMMEDIATE, "/error", "sis", path, -1, "Could not open file" );
            return 0;
        }
    }
    else
    {
        maybe_activate_jack_client();
        clear_all_patches();
    }

    project_file = std::move( new_filename );

    lo_send_from( nsm_addr, losrv, LO_TT_IMMEDIATE, "/reply", "ss", path, "OK" );

    return 0;
}

void
announce ( const char *nsm_url, const char *client_name, const char *process_name )
{
    printf( "[nmxt-patch] Announcing to NSM\n" );

    lo_address_ptr to( lo_address_new_from_url( nsm_url ) );

    int pid = static_cast<int>( getpid() );

    lo_send_from( to.get(), losrv, LO_TT_IMMEDIATE, "/nsm/server/announce", "sssiii",
                  client_name,
                  ":switch:",
                  process_name,
                  0, /* api_major_version */
                  8, /* api_minor_version */
                  pid );
}

void
init_osc ( const char *osc_port )
{
    losrv = lo_server_new( osc_port, nullptr );
    //error_handler );

    malloc_string url( lo_server_get_url( losrv ) );
    printf("[nmxt-patch] OSC: %s\n", url.get());

    lo_server_add_method( losrv, "/nsm/client/save", "", osc_save, nullptr );
    lo_server_add_method( losrv, "/nsm/client/open", "sss", osc_open, nullptr );
    lo_server_add_method( losrv, "/error", "sis", osc_announce_error, nullptr );
    lo_server_add_method( losrv, "/reply", "ssss", osc_announce_reply, nullptr );
}

std::unique_ptr<port_notification_record>
dequeue_new_port ( void )
{
    int size = 0;

    if ( sizeof( int ) == jack_ringbuffer_peek( port_ringbuffer.get(), reinterpret_cast<char *>( &size ), sizeof( int ) ) )
    {
        if ( size >= static_cast<int>( sizeof( port_notification_header ) ) &&
             ( static_cast<int>( jack_ringbuffer_read_space( port_ringbuffer.get() ) ) >= size ) )
        {
            std::vector<char> buf( size );

            jack_ringbuffer_read( port_ringbuffer.get(), buf.data(), size );

            buf.back() = '\0'; // the writer already terminates the name; this just guarantees it

            port_notification_header header;
            memcpy( &header, buf.data(), sizeof( header ) );

            auto pr = std::make_unique<port_notification_record>();
            pr->len = header.len;
            pr->reg = header.reg;
            pr->port = buf.data() + sizeof( header );

            return pr;
        }
    }

    return nullptr;
}

void
check_for_new_ports ( void )
{
    std::unique_ptr<port_notification_record> p;

    while ( ( p = dequeue_new_port() ) )
    {
        if ( p->reg )
            handle_new_port( p->port.c_str() );
        else
            remove_known_port( p->port.c_str() );
    }
}

void
port_registration_callback( jack_port_id_t id, int reg, void *arg )
{
    jack_port_t *p = jack_port_by_id( client.get(), id );

    if (!p)
        return;

    const char *port = jack_port_name( p );

    if (!port)
        return;

    int size = static_cast<int>( strlen(port) + 1 + sizeof( port_notification_header ) );

    std::vector<char> pr( size );

    port_notification_header header = { size, reg };

    memcpy( pr.data(), &header, sizeof( header ) );
    memcpy( pr.data() + sizeof( header ), port, strlen( port ) + 1 );

    if ( size != static_cast<int>( jack_ringbuffer_write( port_ringbuffer.get(), pr.data(), size ) ) )
    {
        fprintf( stderr, "[nmxt-patch] ERROR: port notification buffer overrun\n" );
    }

    //    enqueue_new_port( port, reg );
}

int
main ( int argc, char **argv )
{

    //Command line parameters
    static const struct option long_options[] =
    {
        { "help",    no_argument,       nullptr, 'h' },
        { "save",    required_argument, nullptr, 's' },
        { "client",  required_argument, nullptr, 'c' },
        { "version", no_argument,       nullptr, 'v' },
        { nullptr, 0, nullptr, 0 }
    };

    int option_index = 0;
    int c = 0;

    while ( ( c = getopt_long_only( argc, argv, "s:c:", long_options, &option_index ) ) != -1 )
    {
        switch ( c )
        {
            case 'h':
            {
                constexpr const char *usage =
                    "nmxt-patch - Remember and restore the JACK Audio Connection Kit Graph in NSM or standalone.\n\n"
                    "Usage:\n"
                    "  nmxt-patch [filename]       Restore a snapshot from --save and monitor.\n"
                    "  nmxt-patch --help\n"
                    "\n"
                    "Options:\n"
                    "  --help             Show this screen and exit\n"
                    "  --version          Show version and exit\n"
                    "  --save <file>      Save current connection snapshot to file and exit\n"
                    "  --client <name>    Restrict --save to a single JACK client\n"
                    "";

                puts ( usage );
                exit(0);
                break;
            }
            case 's':
            {
                //save is handled below.
                break;
            }
            case 'c':
            {
                save_client_filter = optarg;
                break;
            }
            case 'v':
            {
                printf("%s\n", VERSION);
                exit(0);
                break;
            }
        }
    }

    jack_status_t status;
    client.reset( jack_client_open( APP_TITLE, JackNullOption, &status ) );

    if ( ! client )
    {
        fprintf( stderr, "[nmxt-patch] Could not register JACK client\n" );
        exit(1);
    }

    jack_set_port_registration_callback( client.get(), port_registration_callback, nullptr );

    port_ringbuffer.reset( jack_ringbuffer_create( 1024 * 8 ) );

    set_traps();

    if ( argc > 1 )
    {
        maybe_activate_jack_client();

        if ( ! strcmp( argv[1], "--save" ) )
        {
            if ( save_client_filter &&
                 ( argc < 4 || strcmp( argv[3], save_client_filter ) ) )
            {
                /* filter already parsed via getopt */
            }

            if ( argc > 2 )
            {
                //To not discard temporarily missing clients we need to load the current ones from file first.
                if ( read_config( argv[2] ) ) // --save parameter
                {
                    register_prexisting_ports();
                }

                printf( "[nmxt-patch] Standalone: Saving current graph to: %s\n", argv[2] );
                snapshot( argv[2] );
                die();
            }
        }
        else
        {
            if ( save_client_filter )
            {
                fprintf( stderr,
                         "[nmxt-patch] --client may only be used together with --save\n" );
                exit(1);
            }

            // Enter standalone command line mode. This is without NSM.
            if ( read_config( argv[1] ) )
            {
                maybe_activate_jack_client();
                register_prexisting_ports();
            }
        }

        printf( "[nmxt-patch] Monitoring in standalone mode…\n" );

        for ( ;; )
        {
            usleep( 50000 );

            if ( die_now )
                die();

            check_for_new_ports();
        }
    }

    init_osc( nullptr );

    const char *nsm_url = getenv( "NSM_URL" );

    if ( nsm_url )
    {
        announce( nsm_url, APP_TITLE, argv[0] );
    }
    else
    {
        fprintf( stderr, "[nmxt-patch] Could not register as NSM client.\n" );
        exit(1);
    }

    for ( ;; )
    {
        lo_server_recv_noblock( losrv, 200 );

        if ( client_active )
            check_for_new_ports();

        if ( die_now )
            die();
    }
}

#endif  // NMXT_PATCH_SUPPORT
