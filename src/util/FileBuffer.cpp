#include <format>
#include <sys/mman.h>

#include "FileBuffer.hpp"
#include "FileWrapper.hpp"
#include "util/Logs.hpp"
#include "util/Panic.hpp"

FileBuffer::FileBuffer( const char* fn )
{
    FileWrapper file( fn, "rb" );
    if( !file )
    {
        mclog( LogLevel::Error, "Failed to open file: %s", fn );
        throw FileException( std::format( "Failed to open file: {}", fn ) );
    }

    mclog( LogLevel::Debug, "Buffering file: %s", fn );

    fseek( file, 0, SEEK_END );
    m_size = ftell( file );
    fseek( file, 0, SEEK_SET );

    if( m_size == 0 )
    {
        mclog( LogLevel::Info, "File is empty: %s", fn );
        return;
    }

    auto map = mmap( nullptr, m_size, PROT_READ, MAP_PRIVATE, fileno( file ), 0 );
    if( map == MAP_FAILED )
    {
        mclog( LogLevel::Error, "Failed to map file: %s", fn );
        throw FileException( std::format( "Failed to map file: {}", fn ) );
    }
    m_data = (const char*)map;
}

FileBuffer::FileBuffer( FILE* file )
{
    if( !file )
    {
        mclog( LogLevel::Error, "File pointer is null" );
        throw FileException( "File pointer is null" );
    }

    fseek( file, 0, SEEK_END );
    m_size = ftell( file );
    fseek( file, 0, SEEK_SET );

    if( m_size == 0 )
    {
        mclog( LogLevel::Info, "File is empty" );
        return;
    }

    auto map = mmap( nullptr, m_size, PROT_READ, MAP_PRIVATE, fileno( file ), 0 );
    if( map == MAP_FAILED )
    {
        mclog( LogLevel::Error, "Failed to map file" );
        throw FileException( "Failed to map file" );
    }
    m_data = (const char*)map;
}

static FILE* ResolveFile( const std::shared_ptr<FileWrapper>& file )
{
    if( !file || !*file )
    {
        mclog( LogLevel::Error, "File handle is null" );
        throw FileBuffer::FileException( "File handle is null" );
    }
    return (FILE*)*file;
}

FileBuffer::FileBuffer( const std::shared_ptr<FileWrapper>& file )
    : FileBuffer( ResolveFile( file ) )
{
}

void FileBuffer::MakeReady()
{
    if( !m_data ) return;
    madvise( (void*)m_data, m_size, MADV_SEQUENTIAL );
    madvise( (void*)m_data, m_size, MADV_WILLNEED );
}

FileBuffer::~FileBuffer()
{
    if( m_data ) munmap( (void*)m_data, m_size );
}
