#include <algorithm>

#include "ChunkSink.hpp"
#include "TextureFormats.hpp"
#include "util/Panic.hpp"
#include "vulkan/ext/Texture.hpp"

TextureChunkSink::TextureChunkSink( VlkDevice& device, MipGen* mipGen, uint32_t maxDimension2D )
    : m_device( device )
    , m_mipGen( mipGen )
    , m_maxDim( maxDimension2D )
{
}

bool TextureChunkSink::Begin( uint32_t width, uint32_t height, Colorspace , int orientation, bool hdr )
{
    if( width == 0 || height == 0 ) return false;
    if( std::max( width, height ) > m_maxDim ) return false;

    m_texture = Texture::BeginChunks( m_device, width, height, hdr ? HdrFormat : SdrFormat, true, m_mipGen, orientation );
    if( !m_texture ) return false;

    m_width = width;
    m_height = height;
    m_orientation = orientation;
    return true;
}

void TextureChunkSink::Push( const void* rows, uint32_t count )
{
    CheckPanic( m_texture != nullptr, "Push without active chunkBuf texture" );
    m_texture->PushChunk( m_device, rows, m_texture->RowsWritten(), count );
}

void TextureChunkSink::Finish()
{
    m_texture->FinishChunks( m_device, m_fences );
}

TextureChunkSink::~TextureChunkSink()
{
    Abort();
}

void TextureChunkSink::Abort()
{
    m_texture.reset();
    m_fences.clear();
}

TextureChunkSink::Taken TextureChunkSink::Take()
{
    return Taken {
        .texture = std::move( m_texture ),
        .fences = std::move( m_fences ),
        .width = m_width,
        .height = m_height,
        .orientation = m_orientation
    };
}
