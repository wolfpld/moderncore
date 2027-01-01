#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <string_view>

#include "DicomLoader.hpp"
#include "util/Bitmap.hpp"
#include "util/FileBuffer.hpp"
#include "util/FileWrapper.hpp"
#include "util/Logs.hpp"
#include "util/Panic.hpp"

namespace
{

enum Tag: uint32_t
{
    TagSamplesPerPixel       = 0x00280002,
    TagPhotometricInterp     = 0x00280004,
    TagPlanarConfiguration   = 0x00280006,
    TagNumberOfFrames        = 0x00280008,
    TagRows                  = 0x00280010,
    TagColumns               = 0x00280011,
    TagBitsAllocated         = 0x00280100,
    TagBitsStored            = 0x00280101,
    TagHighBit               = 0x00280102,
    TagPixelRepresentation   = 0x00280103,
    TagWindowCenter          = 0x00281050,
    TagWindowWidth           = 0x00281051,
    TagRescaleIntercept      = 0x00281052,
    TagRescaleSlope          = 0x00281053,
    TagPixelData             = 0x7FE00010,
};

constexpr uint32_t TagItem     = 0xFFFEE000;
constexpr uint32_t TagItemEnd  = 0xFFFEE0DD;
constexpr uint16_t TagItemDelimElem = 0xE00D;

constexpr std::string_view TsImplicitLE = "1.2.840.10008.1.2";
constexpr std::string_view TsExplicitBE = "1.2.840.10008.1.2.2";

inline uint16_t ReadU16( const uint8_t* p, bool big )
{
    return big ? uint16_t( p[0] ) << 8 | p[1]
               : uint16_t( p[1] ) << 8 | p[0];
}

inline uint32_t ReadU32( const uint8_t* p, bool big )
{
    if( big ) return uint32_t( p[0] ) << 24 | uint32_t( p[1] ) << 16 | uint32_t( p[2] ) << 8 | p[3];
    return uint32_t( p[3] ) << 24 | uint32_t( p[2] ) << 16 | uint32_t( p[1] ) << 8 | p[0];
}

bool IsLongVR( const uint8_t* vr )
{
    const std::string_view s( (const char*)vr, 2 );
    return s == "OB" || s == "OD" || s == "OF" || s == "OL" || s == "OV" || s == "OW" ||
           s == "SQ" || s == "UC" || s == "UD" || s == "UN" || s == "UO" ||
           s == "UR" || s == "UT";
}

bool TextEquals( const uint8_t* v, size_t len, const char* lit )
{
    while( len > 0 && ( v[len-1] == 0 || v[len-1] == ' ' ) ) len--;
    return strlen( lit ) == len && memcmp( v, lit, len ) == 0;
}

double ParseFirstNumber( const uint8_t* v, size_t len, bool* ok = nullptr )
{
    char buf[64];
    size_t i = 0;
    while( i + 1 < sizeof( buf ) && i < len && v[i] != '\\' && v[i] != 0 )
    {
        buf[i] = char( v[i] );
        i++;
    }
    buf[i] = 0;

    const char* start = buf;
    while( *start == ' ' ) start++;
    if( *start == 0 ) { if( ok ) *ok = false; return 0.0; }

    char* end = nullptr;
    const double d = strtod( start, &end );
    if( ok ) *ok = end != start;
    return d;
}

bool SkipItemContents( const uint8_t* data, size_t size, size_t& p, bool implicit, bool big, int depth );

bool SkipSeqContents( const uint8_t* data, size_t size, size_t& p, bool implicit, bool big, int depth )
{
    if( depth > 32 ) return false;

    while( p + 8 <= size )
    {
        const uint32_t tag = uint32_t( ReadU16( data + p, big ) ) << 16 | ReadU16( data + p + 2, big );
        const uint32_t len = ReadU32( data + p + 4, big );
        p += 8;

        if( tag == TagItemEnd ) return true;
        if( tag != TagItem ) return false;

        if( len == 0xFFFFFFFF )
        {
            if( !SkipItemContents( data, size, p, implicit, big, depth + 1 ) ) return false;
        }
        else
        {
            if( p + len > size ) return false;
            p += len;
        }
    }
    return false;
}

bool SkipItemContents( const uint8_t* data, size_t size, size_t& p, bool implicit, bool big, int depth )
{
    if( depth > 32 ) return false;

    while( p + 8 <= size )
    {
        const uint16_t group = ReadU16( data + p, big );
        const uint16_t elem = ReadU16( data + p + 2, big );

        if( group == 0xFFFE )
        {
            p += 8;
            return elem == TagItemDelimElem;
        }

        uint32_t len;
        size_t hdr;
        if( implicit )
        {
            len = ReadU32( data + p + 4, big );
            hdr = 8;
        }
        else
        {
            const uint8_t* vr = data + p + 4;
            if( !( vr[0] >= 'A' && vr[0] <= 'Z' && vr[1] >= 'A' && vr[1] <= 'Z' ) ) return false;
            if( IsLongVR( vr ) )
            {
                if( p + 12 > size ) return false;
                len = ReadU32( data + p + 8, big );
                hdr = 12;
            }
            else { len = ReadU16( data + p + 6, big ); hdr = 8; }
        }

        p += hdr;

        if( len == 0xFFFFFFFF )
        {
            if( !SkipSeqContents( data, size, p, implicit, big, depth + 1 ) ) return false;
            continue;
        }

        if( p + len > size ) return false;
        p += len;
    }
    return false;
}

}

DicomLoader::DicomLoader( std::shared_ptr<FileWrapper> file )
    : m_file( std::move( file ) )
{
    fseek( *m_file, 0, SEEK_SET );

    uint8_t head[132];
    if( !m_file->Read( head, sizeof( head ) ) ) return;
    if( memcmp( head + 128, "DICM", 4 ) != 0 ) return;

    FileBuffer buffer( m_file );
    if( buffer.size() < 132 ) return;
    m_valid = ParseHeader( (const uint8_t*)buffer.data(), buffer.size() );
}

bool DicomLoader::IsValid() const
{
    return m_valid;
}

bool DicomLoader::ParseHeader( const uint8_t* data, size_t size )
{
    size_t p = 132;
    std::string_view transferSyntax;
    while( p + 8 <= size )
    {
        if( ReadU16( data + p, false ) != 0x0002 ) break;

        const uint8_t* vr = data + p + 4;
        if( !( vr[0] >= 'A' && vr[0] <= 'Z' && vr[1] >= 'A' && vr[1] <= 'Z' ) ) break;

        uint32_t len;
        size_t hdr;
        if( IsLongVR( vr ) )
        {
            if( p + 12 > size ) break;
            len = ReadU32( data + p + 8, false );
            hdr = 12;
        }
        else { len = ReadU16( data + p + 6, false ); hdr = 8; }
        if( p + hdr + len > size ) break;

        if( ReadU16( data + p + 2, false ) == 0x0010 )
        {
            transferSyntax = std::string_view( (const char*)data + p + hdr, len );
        }

        p += hdr + len;
    }

    while( !transferSyntax.empty() && ( transferSyntax.back() == 0 || transferSyntax.back() == ' ' ) )
    {
        transferSyntax.remove_suffix( 1 );
    }

    const bool implicit = transferSyntax == TsImplicitLE;
    const bool declaredBig = transferSyntax == TsExplicitBE;

    auto attempt = [&]( bool impl, bool big ) -> bool
    {
        Info info;
        if( !ParseDataset( info, data, size, p, impl, big ) ) return false;
        if( !ValidateInfo( info ) ) return false;
        m_info = info;
        return true;
    };

    if( implicit ) return attempt( true, false );

    if( attempt( false, declaredBig ) ) return true;
    if( attempt( false, !declaredBig ) ) return true;
    if( attempt( true, false ) ) return true;

    return false;
}

bool DicomLoader::ParseDataset( Info& info, const uint8_t* data, size_t size, size_t start, bool implicit, bool big )
{
    size_t p = start;
    bool haveCenter = false, haveWidth = false;

    while( p + 8 <= size )
    {
        const uint16_t group = ReadU16( data + p, big );
        const uint16_t elem = ReadU16( data + p + 2, big );
        const uint32_t tag = uint32_t( group ) << 16 | elem;

        const uint8_t* val;
        uint32_t len;
        size_t hdr;

        if( implicit )
        {
            len = ReadU32( data + p + 4, big );
            val = data + p + 8;
            hdr = 8;
        }
        else
        {
            const uint8_t* vr = data + p + 4;
            if( !( vr[0] >= 'A' && vr[0] <= 'Z' && vr[1] >= 'A' && vr[1] <= 'Z' ) ) return false;
            if( IsLongVR( vr ) )
            {
                if( p + 12 > size ) return false;
                len = ReadU32( data + p + 8, big );
                val = data + p + 12;
                hdr = 12;
            }
            else { len = ReadU16( data + p + 6, big ); val = data + p + 8; hdr = 8; }
        }

        if( len == 0xFFFFFFFF )
        {
            if( tag == TagPixelData ) return false;
            p += hdr;
            if( !SkipSeqContents( data, size, p, implicit, big, 0 ) ) return false;
            continue;
        }

        if( p + hdr + len > size ) return false;

        switch( tag )
        {
        case TagRows:                if( len >= 2 ) info.rows = ReadU16( val, big ); break;
        case TagColumns:             if( len >= 2 ) info.columns = ReadU16( val, big ); break;
        case TagBitsAllocated:       if( len >= 2 ) info.bitsAllocated = ReadU16( val, big ); break;
        case TagBitsStored:          if( len >= 2 ) info.bitsStored = ReadU16( val, big ); break;
        case TagHighBit:             if( len >= 2 ) info.highBit = ReadU16( val, big ); break;
        case TagSamplesPerPixel:     if( len >= 2 ) info.samples = ReadU16( val, big ); break;
        case TagPlanarConfiguration: if( len >= 2 ) info.planar = ReadU16( val, big ); break;
        case TagPixelRepresentation: if( len >= 2 ) info.pixelSigned = ReadU16( val, big ) != 0; break;
        case TagNumberOfFrames:      info.frames = uint32_t( ParseFirstNumber( val, len ) ); break;
        case TagRescaleIntercept:    info.rescaleIntercept = ParseFirstNumber( val, len ); break;
        case TagRescaleSlope:        info.rescaleSlope = ParseFirstNumber( val, len ); break;
        case TagWindowCenter:
        {
            bool ok = false;
            const double c = ParseFirstNumber( val, len, &ok );
            if( ok )
            {
                info.windowCenter = c;
                haveCenter = true;
            }
            break;
        }
        case TagWindowWidth:
        {
            bool ok = false;
            const double w = ParseFirstNumber( val, len, &ok );
            if( ok )
            {
                info.windowWidth = w;
                haveWidth = true;
            }
            break;
        }
        case TagPhotometricInterp:
            if( TextEquals( val, len, "MONOCHROME1" ) ) info.photo = Photo::Mono1;
            else if( TextEquals( val, len, "MONOCHROME2" ) ) info.photo = Photo::Mono2;
            else if( TextEquals( val, len, "RGB" ) ) info.photo = Photo::Rgb;
            else if( TextEquals( val, len, "YBR_FULL" ) ) info.photo = Photo::YbrFull;
            else info.photo = Photo::Unsupported;
            break;
        case TagPixelData:
            info.pixelOffset = size_t( val - data );
            info.pixelSize = len;
            info.hasWindow = haveCenter && haveWidth;
            info.pixelFound = true;
            info.big = big;
            if( info.bitsStored == 0 ) info.bitsStored = info.bitsAllocated;
            if( info.highBit == UINT32_MAX ) info.highBit = info.bitsStored > 0 ? info.bitsStored - 1 : 0;
            return true;
        default: break;
        }

        p += hdr + len;
    }

    return false;
}

bool DicomLoader::ValidateInfo( const Info& info )
{
    if( !info.pixelFound ) return false;
    if( info.rows == 0 || info.columns == 0 ) return false;
    if( info.bitsAllocated != 8 && info.bitsAllocated != 16 ) return false;
    if( info.bitsStored == 0 || info.bitsStored > info.bitsAllocated ) return false;
    if( info.highBit < info.bitsStored - 1 || info.highBit >= info.bitsAllocated ) return false;

    if( info.samples == 1 )
    {
        if( info.photo != Photo::Mono1 && info.photo != Photo::Mono2 ) return false;
    }
    else if( info.samples == 3 )
    {
        if( info.bitsAllocated != 8 ) return false;
        if( info.photo != Photo::Rgb && info.photo != Photo::YbrFull ) return false;
        if( info.planar > 1 ) return false;
    }
    else
    {
        return false;
    }

    const size_t need = size_t( info.rows ) * info.columns * info.samples * ( info.bitsAllocated / 8 );
    return info.pixelSize >= need;
}

namespace
{

struct Pixel
{
    uint32_t rows;
    uint32_t columns;
    uint32_t bitsAllocated;
    uint32_t bitsStored;
    uint32_t highBit;
    uint32_t planar;
    double slope;
    double intercept;
    double windowCenter;
    double windowWidth;
    bool hasWindow;
    bool pixelSigned;
    bool big;
    int photo;
};

inline uint8_t ToU8( double v )
{
    if( v <= 0.0 ) return 0;
    if( v >= 255.0 ) return 255;
    return uint8_t( v + 0.5 );
}

void RenderMono( const Pixel& px, const uint8_t* pix, uint32_t* out )
{
    const size_t count = size_t( px.rows ) * px.columns;
    const bool b16 = px.bitsAllocated == 16;
    const uint32_t shift = px.highBit + 1 - px.bitsStored;
    const uint32_t mask = ( 1u << px.bitsStored ) - 1u;
    const uint32_t signBit = 1u << ( px.bitsStored - 1 );

    auto ValueAt = [&]( size_t i ) -> double
    {
        const uint32_t raw = b16 ? ReadU16( pix + i * 2, px.big ) : pix[i];
        const uint32_t sample = ( raw >> shift ) & mask;
        const double v = px.pixelSigned && ( sample & signBit )
            ? double( int32_t( sample ) - int32_t( 1u << px.bitsStored ) )
            : double( sample );
        return v * px.slope + px.intercept;
    };

    double lo, hi;
    if( px.hasWindow )
    {
        const double w = px.windowWidth > 1.0 ? px.windowWidth : 1.0;
        lo = px.windowCenter - 0.5 - ( w - 1.0 ) * 0.5;
        hi = px.windowCenter - 0.5 + ( w - 1.0 ) * 0.5;
    }
    else
    {
        double mn = 1e300, mx = -1e300;
        for( size_t i = 0; i < count; i++ )
        {
            const double v = ValueAt( i );
            if( v < mn ) mn = v;
            if( v > mx ) mx = v;
        }
        lo = mn;
        hi = mx > mn ? mx : mn + 1.0;
    }

    const double scale = 255.0 / ( hi - lo > 0.0 ? hi - lo : 1.0 );
    const bool invert = px.photo == 1;

    for( size_t i = 0; i < count; i++ )
    {
        const double y = ( ValueAt( i ) - lo ) * scale;
        int g = ToU8( y );
        if( invert ) g = 255 - g;
        out[i] = uint32_t( g ) | uint32_t( g ) << 8 | uint32_t( g ) << 16 | 0xff000000u;
    }
}

void RenderColor( const Pixel& px, const uint8_t* pix, uint32_t* out )
{
    const size_t count = size_t( px.rows ) * px.columns;
    const bool ybr = px.photo == 3;

    if( px.planar == 1 )
    {
        const uint8_t* r = pix;
        const uint8_t* g = pix + count;
        const uint8_t* b = pix + count * 2;
        for( size_t i = 0; i < count; i++ )
        {
            uint8_t rr, gg, bb;
            if( ybr )
            {
                const double y = r[i], cb = g[i] - 128.0, cr = b[i] - 128.0;
                rr = ToU8( y + 1.402 * cr );
                gg = ToU8( y - 0.344136 * cb - 0.714136 * cr );
                bb = ToU8( y + 1.772 * cb );
            }
            else { rr = r[i]; gg = g[i]; bb = b[i]; }
            out[i] = rr | uint32_t( gg ) << 8 | uint32_t( bb ) << 16 | 0xff000000u;
        }
    }
    else
    {
        for( size_t i = 0; i < count; i++ )
        {
            uint8_t rr, gg, bb;
            if( ybr )
            {
                const double y = pix[i*3], cb = pix[i*3+1] - 128.0, cr = pix[i*3+2] - 128.0;
                rr = ToU8( y + 1.402 * cr );
                gg = ToU8( y - 0.344136 * cb - 0.714136 * cr );
                bb = ToU8( y + 1.772 * cb );
            }
            else { rr = pix[i*3]; gg = pix[i*3+1]; bb = pix[i*3+2]; }
            out[i] = rr | uint32_t( gg ) << 8 | uint32_t( bb ) << 16 | 0xff000000u;
        }
    }
}

}

std::unique_ptr<Bitmap> DicomLoader::Load()
{
    CheckPanic( m_valid, "Invalid DICOM file" );

    FileBuffer buffer( m_file );
    const uint8_t* data = (const uint8_t*)buffer.data();

    if( m_info.pixelOffset + m_info.pixelSize > buffer.size() )
    {
        mclog( LogLevel::Error, "DICOM pixel data out of bounds" );
        return nullptr;
    }

    Pixel px;
    px.rows = m_info.rows;
    px.columns = m_info.columns;
    px.bitsAllocated = m_info.bitsAllocated;
    px.bitsStored = m_info.bitsStored;
    px.highBit = m_info.highBit;
    px.planar = m_info.planar;
    px.slope = m_info.rescaleSlope;
    px.intercept = m_info.rescaleIntercept;
    px.windowCenter = m_info.windowCenter;
    px.windowWidth = m_info.windowWidth;
    px.hasWindow = m_info.hasWindow;
    px.pixelSigned = m_info.pixelSigned;
    px.big = m_info.big;
    switch( m_info.photo )
    {
    case Photo::Mono1:    px.photo = 1; break;
    case Photo::Rgb:      px.photo = 2; break;
    case Photo::YbrFull:  px.photo = 3; break;
    default:              px.photo = 0; break;
    }

    const uint8_t* pix = data + m_info.pixelOffset;
    auto bmp = std::make_unique<Bitmap>( m_info.columns, m_info.rows );
    uint32_t* out = (uint32_t*)bmp->Data();

    if( m_info.samples == 1 ) RenderMono( px, pix, out );
    else RenderColor( px, pix, out );

    mclog( LogLevel::Info, "DICOM loaded: %ux%u, %u-bit %s%s",
           m_info.columns, m_info.rows, m_info.bitsAllocated,
           m_info.samples == 1 ? "mono" : "rgb",
           m_info.frames > 1 ? " (first frame)" : "" );
    return bmp;
}
