#include <limits>
#include <chrono>
#include <omp.h>
#include "xtexture_compiler.h"
#include "dependencies/xbmp_tools/src/xbmp_tools.h"
#include "dependencies/crunch/inc/crnlib.h"
#include "../xtexture_rsc_descriptor.h"
#include "../xtexture_file.h"
#include "dependencies/basis_universal/encoder/basisu_enc.h"
#include "dependencies/basis_universal/encoder/basisu_uastc_enc.h"
#include "dependencies/basis_universal/encoder/basisu_uastc_hdr_4x4_enc.h"
#include "dependencies/basis_universal/encoder/basisu_comp.h"
#define XTEXTURE_BASIS_IMPLEMENTATION       // Basis's transcoder in the compiler (after the encoder's headers: its ASTC helpers once): the encoder needs it, and the file's read-back
#include "../xtexture_basis.h"
#include "dependencies/xproperty/source/sprop/property_sprop_xtextfile_serializer.h"
#include "compressonator.h"   // cmp_compressonatorlib/compressonator.h (the case matters off Windows)
#include "common.h"           // cmp_compressonatorlib/common.h: CMP_CMIPS (the GPU path allocates its mip set as CMP_ProcessTexture does)
#include "xtexture_gpu_encoder.h"
#include <iostream>
#include "half.h"
#include "dependencies/xmath/source/xmath_flinear.h"
#include "dependencies/xbitmap/source/bridges/xserializer/xbitmap_to_xserializer.h"

#include "dependencies/xproperty/source/xcore/my_properties.cpp"

namespace crnlib
{
    extern std::uint32_t g_number_of_processors;
}

//---------------------------------------------------------------------------------------------

struct implementation final : xtexture_compiler::instance
{
    using state    = xresource_pipeline::state;
    using msg_type = xresource_pipeline::msg_type;

    xtexture_rsc::descriptor                        m_Descriptor;
    std::unordered_map<std::wstring, int>           m_BitmapHash;
    std::vector<xbitmap>                            m_Bitmaps;
    xbitmap                                         m_FinalBitmap;
    std::vector<std::vector<std::byte>>             m_UASTC;            // super compression: each mip's stored bytes (MipSet's order: mip * faces + face) - UASTC blocks or ETC1S slices; empty: plain
    xtexture_file::stored_encoding                  m_StoredEncoding = xtexture_file::stored_encoding::NATIVE;
    void*                                           m_pDDSData;
    bool                                            m_HasMixes;
    xtexture_gpu::encoder                           m_GPU;              // block compression on the GPU (made the first time a texture can use it)
    int                                             m_GPUState = -1;    // -1 not tried yet, 0 no GPU, 1 ready
    bool                                            m_bCubeMap;

    //---------------------------------------------------------------------------------------------
/*
    xcore::guid::rcfull<> getResourcePipelineFullGuid() const noexcept override
    {
        return xtexture_rsc::full_guid_v;
    }
*/
    //---------------------------------------------------------------------------------------------

    xerr onCompile(void) override
    {
        //
        // Read the descriptor file...
        //
        {
            xproperty::settings::context    Context{};
            auto                            DescriptorFileName = std::format(L"{}/{}/Descriptor.txt", m_ProjectPaths.m_Project, m_InputSrcDescriptorPath);

            if ( auto Err = m_Descriptor.Serialize(true, DescriptorFileName, Context); Err)
                return Err;
        }

        //
        // Do a quick validation of the descriptor
        //
        if (auto Err = DoValidation(); Err )
            return Err;

        if (m_Descriptor.m_SuperCompression == xtexture_rsc::super_compression::BASIS_UASTC && !UASTCTarget())
            LogMessage(msg_type::WARNING, "Super Compression BASIS_UASTC does not apply to this texture (its usage or format): compiled with the plain format");
        if (m_Descriptor.m_SuperCompression == xtexture_rsc::super_compression::BASIS_UASTC_HDR && !UASTCHDRTarget())
            LogMessage(msg_type::WARNING, "Super Compression BASIS_UASTC_HDR does not apply to this texture (it is for unsigned BC6H): compiled with the plain format");
        if (m_Descriptor.m_SuperCompression == xtexture_rsc::super_compression::BASIS_ETC1S && !ETC1STarget())
            LogMessage(msg_type::WARNING, "Super Compression BASIS_ETC1S does not apply to this texture (its usage or format): compiled with the plain format");

        // The ORME input is its four titled channels: from here on it is the equivalent mix (O -> R, R -> G, M -> B, E -> A)
        if (const auto* pORME = std::get_if<xtexture_rsc::orme_input>(&m_Descriptor.m_InputVariant))
            m_Descriptor.m_InputVariant = pORME->ToMix();

        // The OpenMP loops (xbmp_tools filters) get the threads the editor gave this compile (-THREADS)
        omp_set_num_threads(getThreadCount());

        //
        // Compile the textures
        //
        // the time of each stage, logged at the end (where a compile spends its time)
        auto        tStage = std::chrono::steady_clock::now();
        std::string Stages;
        auto        Stage  = [&](const char* pName) { const auto t = std::chrono::steady_clock::now(); Stages += std::format(" {} {:.0f} ms,", pName, std::chrono::duration<double, std::milli>(t - tStage).count()); tStage = t; };

        displayProgressBar("Processing ", 0.0f);
        DumpAllFileNamesIntoHash();
        displayProgressBar("Processing ", 0.2f);
        LoopThrowTheHashAndLoadImages();                    Stage("load");
        displayProgressBar("Processing ", 0.4f);
        if (m_HasMixes) CollapseMixes();                    Stage("mixes");
        displayProgressBar("Processing ", 0.6f);
        RunGenericFilters();                                Stage("filters");
        displayProgressBar("Processing ", 1.0f);

        //
        // Now we are ready to compress and serialize our texture
        //
        if ( false && 
             m_Descriptor.m_Compression == xtexture_rsc::compression_format::RGBA_BC1_A1 
          && m_Descriptor.hasAlpha() )
        {
            // Turns out that Compressanator can not handle Color and Alpha compression well in this format
            // It makes the color black for the transparent pixels...
            // Seems like crunch has also this problem...
            LogMessage(msg_type::INFO, "using Crunch as the compression compiler" );
            UseCrunch();
        }
        else
        {
            LogMessage(msg_type::INFO, "using Compressonator as the compression compiler");
            UseCompressonatorHDRFriendlyFormat();
            UseCompressonator();                            Stage("mips and compression");
        }

        //
        // Serialize Final xBitmap
        //
        int Count = 0;
        for (auto& T : m_Target)
        {
            displayProgressBar("Serializing", Count++ / (float)m_Target.size() );

            if (T.m_bValid)
            {
                Serialize(T.m_DataPath);
            }
        }
        displayProgressBar("Serializing", 1);
        Stage("serialize");
        LogMessage(msg_type::INFO, std::format("Stages:{}", Stages));

        return {};
    }

    //---------------------------------------------------------------------------------------------

    xerr DoValidation() const
    {
        {
            std::vector<std::string> Errors;
            m_Descriptor.Validate(Errors);
            if (Errors.empty() == false)
            {
                for (auto& E : Errors)
                {
                    LogMessage( msg_type::ERROR, E );
                }

                return xerr::create_f<state, "The descriptor has validation errors">();
            }
        }

        if (m_Descriptor.m_UsageType == xtexture_rsc::usage_type::TANGENT_NORMAL && m_Descriptor.m_bSRGB)
        {
            LogMessage( msg_type::WARNING, "You have selected SRGB (Gamma) space, this will unnormalize the normals and create problems" );
        }

        if (m_Descriptor.m_UsageType == xtexture_rsc::usage_type::INTENSITY && m_Descriptor.m_bSRGB)
        {
            LogMessage(msg_type::WARNING, "You have selected SRGB (Gamma) space, for an intensity texture... This is unusual...");
        }

        return {};
    }

    //---------------------------------------------------------------------------------------------

    void RunGenericFilters()
    {
        //
        // If the user told us that he does not care about alpha let us make sure is set to 255
        //
        if (m_Descriptor.m_UsageType == xtexture_rsc::usage_type::COLOR ||
            m_Descriptor.m_UsageType == xtexture_rsc::usage_type::TANGENT_NORMAL)
        {
            for (auto& B : m_Bitmaps)
            {
                for (auto& E : B.getMip<xcolori>(0))
                {
                    E.m_A = 255;
                }
            }
        }

        //
        // If we are compressing base on BC1 force the alpha base on the threshold
        //
        if (false) // This should not be needed as the compiler already doing this
        if (m_Descriptor.m_Compression == xtexture_rsc::compression_format::RGBA_BC1_A1)
        {
            for (auto& B : m_Bitmaps)
            {
                xbmp::tools::filters::ForcePunchThroughAlpha(B, m_Descriptor.m_AlphaThreshold);
            }
        }

        //
        // If the user ask us to fill the average color to all the pixels that have alpha...
        // 
        if (m_Descriptor.hasAlpha() && m_Descriptor.m_bFillAveColorByAlpha)
        {
            for (auto& B : m_Bitmaps)
            {
                // If we are doing debugging let us be obvious to what this filter is doing...
                if ( m_DebugType == debug_type::Dz || m_DebugType == debug_type::D1 )
                    xbmp::tools::filters::FillAvrColorBaseOnAlpha(B, m_Descriptor.m_AlphaThreshold );
                else
                    xbmp::tools::filters::FillAvrColorBaseOnAlpha(B, m_Descriptor.m_AlphaThreshold, 1);
            }
        }

        //
        // Make it tillable if requested by the user
        //
        if ( m_Descriptor.m_bTillableFilter)
        {
            if (m_Descriptor.m_UsageType == xtexture_rsc::usage_type::HDR_COLOR)
            {
                for (auto& B : m_Bitmaps)
                {
                    xbmp::tools::filters::MakeBitmapTilableHDR(B, m_Descriptor.m_TilableWidthPercentage, m_Descriptor.m_TilableHeightPercentage);
                }
            }
            else
            {
                for (auto& B : m_Bitmaps)
                {
                    xbmp::tools::filters::MakeBitmapTilable(B, m_Descriptor.m_TilableWidthPercentage, m_Descriptor.m_TilableHeightPercentage);
                }
            }
        }

        //
        // Prepare Normal Map Compressions
        //
        if (m_Descriptor.m_UsageType == xtexture_rsc::usage_type::TANGENT_NORMAL )
        {
            if (m_Descriptor.m_bNormalMapFlipY)
            {
                for (auto& B : m_Bitmaps)
                {
                    for (auto& E : B.getMip<xcolori>(0))
                    {
                        E.m_G = 255 - E.m_G;
                    }
                }
            }

            if (m_Descriptor.m_bNormalizeNormals)
            {
                for (auto& B : m_Bitmaps)
                {
                    for (auto& E : B.getMip<xcolori>(0))
                    {
                        E.setupFromNormal(xmath::fvec3(E.getNormal()).NormalizeSafeCopy());
                    }
                }
            }

            // The BC3 / BC5 channel packing is done after the mips (PackNormalChannels): the mips renormalize the xyz normal, and
            // packed (z = 0) they shrank x and y at every level - the normal maps got flatter with distance
        }

        //
        // Simplify / collapse all the inputs into our final bitmap[0]
        //
        if ( m_Descriptor.m_bConvertToCubeMap && 
                  ( m_Descriptor.m_InputVariant.index() == static_cast<std::size_t>(xtexture_rsc::variant_enum::MIX_SOURCE) 
                 || m_Descriptor.m_InputVariant.index() == static_cast<std::size_t>(xtexture_rsc::variant_enum::SINGLE_INPUT) ))
         {
             if ( m_Descriptor.m_UsageType == xtexture_rsc::usage_type::HDR_COLOR )
             {
                 xbitmap Bitmap;
                 xbmp::tools::filters::ConvertToCubeMapHDR(Bitmap, m_Bitmaps[0], m_Descriptor.m_ToCubeMapFaceResolution, m_Descriptor.m_ToCubeMapUseBilinear);
                 m_Bitmaps[0] = std::move(Bitmap);

                 m_bCubeMap = true;
             }
             else 
             {
                 xbitmap Bitmap;
                 xbmp::tools::filters::ConvertToCubeMap(Bitmap, m_Bitmaps[0], m_Descriptor.m_ToCubeMapFaceResolution, m_Descriptor.m_ToCubeMapUseBilinear );
                 m_Bitmaps[0] = std::move(Bitmap);

                 m_bCubeMap = true;
             }
         }
        else if( m_Descriptor.m_InputVariant.index() == static_cast<std::size_t>(xtexture_rsc::variant_enum::CUBE_INPUT) 
              || m_Descriptor.m_InputVariant.index() == static_cast<std::size_t>(xtexture_rsc::variant_enum::CUBE_INPUT_MIX) )
        {
            assert(m_Bitmaps.size() == 6);

            xbitmap Bitmap;

            auto FaceSize  = m_Bitmaps[0].getFaceSize();
            auto FrameSize = FaceSize * 6;
            auto TotalSize = FrameSize*1 + sizeof(int);
            auto pData     = new std::byte[TotalSize];

            pData[0] = pData[1] = pData[2] = pData[3] = std::byte{0};

            Bitmap.setup
            ( m_Bitmaps[0].getWidth()
            , m_Bitmaps[0].getHeight()
            , m_Bitmaps[0].getFormat()
            , FaceSize
            , { pData, TotalSize }
            , true
            , 1
            , 1
            , true
            );

            // Copy all the cube faces to the destination bitmap
            for (int i = 0; i != 6; ++i)
            {
                const auto& B = m_Bitmaps[i];
                const auto  S = B.getMip<std::byte>(0);
                auto        D = Bitmap.getMip<std::byte>(0, i);
                std::memcpy(D.data(), S.data(), FaceSize);
            }

            // Free all the bitmaps...
            m_Bitmaps.clear();

            // Set out final input bitmap
            m_Bitmaps.push_back(std::move(Bitmap));

            // yes we are a cube map...
            m_bCubeMap = true;
        }

    }

    //---------------------------------------------------------------------------------------------

    // Block compression on the GPU (xtexture_gpu_encoder.h: AMD's CMP_Core kernels, the same algorithms as the CPU path): BC1, BC3, BC4,
    // BC5, BC7 from 8-bit sources. Fills Dst as CMP_ProcessTexture would (one level per mip and face, CMP's own allocations, so CMP_FreeMipSet
    // and the debug DDS export work). false: the CPU path runs - no GPU / no Vulkan / XTEXTURE_NO_GPU, BC1 with 1-bit alpha (its alpha
    // threshold is a CPU option), BC6H (AMD's GPU kernel is a stub), float sources, or a GPU failure
    bool EncodeOnGPU(CMP_MipSet& Src, CMP_MipSet& Dst, const KernelOptions& Ops)
    {
        xtexture_gpu::format Fmt;
        switch (m_Descriptor.m_Compression)
        {
        case xtexture_rsc::compression_format::RGB_BC1:     Fmt = xtexture_gpu::format::BC1; break;
        case xtexture_rsc::compression_format::RGBA_BC3_A8: Fmt = xtexture_gpu::format::BC3; break;
        case xtexture_rsc::compression_format::R_BC4:       Fmt = xtexture_gpu::format::BC4; break;
        case xtexture_rsc::compression_format::RG_BC5:      Fmt = xtexture_gpu::format::BC5; break;
        case xtexture_rsc::compression_format::RGBA_BC7:    Fmt = xtexture_gpu::format::BC7; break;
        default: return false;
        }
        if (Src.m_ChannelFormat != CF_8bit) return false;

        // The Quality slider chooses BC7's encoder (Tomas, 2026-10-31): the GPU's BC7 (AMD's fixed search: it ignores the quality) is 0.2-1 dB
        // under the CPU's on opaque textures and 1.6-3 dB with an alpha that carries its own data (ORME, cutouts) - so a high Quality (and Oz,
        // which is 1.0) gets the CPU, the rest (and O0) the GPU. BC1 / BC3 / BC4 / BC5 match or beat the CPU on the GPU: always the GPU
        if (Fmt == xtexture_gpu::format::BC7 && Ops.fquality >= 0.75f) return false;

        // Worth the GPU's start-up (~150 ms to make a Vulkan device in each compiler process, measured 2026-10-31) only when the encode is big
        // enough. Texels over every mip and face; BC7 costs ~5x more per block.
        // ponytail: fixed thresholds from a 28-core PC (a smaller CPU breaks even sooner); each compiler keeps its own GPU context on
        // purpose - one shared GPU process would let one crash take every compile down (Tomas, 2026-10-31)
        {
            std::uint64_t Texels = 0;
            CMP_CMIPS     Mips;
            for (int Level = 0; Level < Src.m_nMipLevels; ++Level)
                for (int Face = 0; Face < CMP_MaxFacesOrSlices(&Src, Level); ++Face)
                {
                    const auto* p = Mips.GetMipLevel(&Src, Level, Face);
                    Texels += std::uint64_t(p->m_nWidth) * std::uint64_t(p->m_nHeight);
                }
            // break-even on this PC: CPU BC1 ~87 ns/texel and BC7 ~313 ns/texel on 28 threads against ~0.4 s of start-up (lower on smaller CPUs)
            // (XTEXTURE_GPU_MIN_TEXELS replaces the threshold: the calibration knob for another machine, 0 = always the GPU)
            const char* pMin = xtexture_env::Env("XTEXTURE_GPU_MIN_TEXELS");
            // (measured warm 2026-10-31: start-up ~150 ms - instance 121 ms is the NVIDIA driver itself, device 29 ms; a 1024^2 BC1 / BC5
            //  already compiles as fast as on the CPU, a 2048^2 BC7 in 0.90 s vs 1.65 s. The first run after a rebuild is slower: driver caches)
            if (Texels < (pMin ? std::strtoull(pMin, nullptr, 10) : (Fmt == xtexture_gpu::format::BC7 ? 256u * 1024u : 1024u * 1024u))) return false;
        }

        if (m_GPUState < 0)
        {
            m_GPUState = m_GPU.Init() ? 1 : 0;
            LogMessage(msg_type::INFO, m_GPUState ? std::format("Block compression on the GPU: {}", m_GPU.getDeviceName()) : std::string("Block compression on the CPU (no GPU)"));
        }
        if (!m_GPUState) return false;

        const auto tEncode = std::chrono::steady_clock::now();
        CMP_CMIPS CMips;
        Dst.m_Flags         = MS_FLAG_Default;
        Dst.m_format        = Ops.format;
        Dst.m_nHeight       = Src.m_nHeight;
        Dst.m_nWidth        = Src.m_nWidth;
        CMP_Format2FourCC(Dst.m_format, &Dst);
        Dst.m_ChannelFormat = CF_Compressed;
        Dst.m_nMaxMipLevels = Src.m_nMaxMipLevels;
        Dst.m_nMipLevels    = 1;
        Dst.m_nBlockWidth   = 4;
        Dst.m_nBlockHeight  = 4;
        Dst.m_nBlockDepth   = 1;
        Dst.m_nDepth        = Src.m_nDepth;
        Dst.m_TextureType   = Src.m_TextureType;
        if (!CMips.AllocateMipSet(&Dst, CF_Compressed, TDT_ARGB, Dst.m_TextureType, Src.m_nWidth, Src.m_nHeight, Dst.m_nDepth)) return false;
        Dst.m_nMipLevels = Src.m_nMipLevels;

        auto Fail = [&] { LogMessage(msg_type::WARNING, "The GPU block compression failed: compressing on the CPU"); CMP_FreeMipSet(&Dst); std::memset(&Dst, 0, sizeof(Dst)); return false; };
        std::vector<std::uint8_t> Blocks;
        for (int Level = 0; Level < Src.m_nMipLevels; ++Level)
            for (int Face = 0; Face < CMP_MaxFacesOrSlices(&Src, Level); ++Face)
            {
                const auto* pIn = CMips.GetMipLevel(&Src, Level, Face);
                if (!m_GPU.Encode(Fmt, pIn->m_pbData, pIn->m_nWidth, pIn->m_nHeight, Ops.fquality, Blocks)) return Fail();
                auto* pOut = CMips.GetMipLevel(&Dst, Level, Face);
                if (!CMips.AllocateCompressedMipLevelData(pOut, pIn->m_nWidth, pIn->m_nHeight, static_cast<CMP_DWORD>(Blocks.size()))) return Fail();
                std::memcpy(pOut->m_pbData, Blocks.data(), Blocks.size());
            }
        const auto* p0 = CMips.GetMipLevel(&Dst, 0, 0);
        Dst.dwWidth = p0->m_nWidth; Dst.dwHeight = p0->m_nHeight; Dst.dwDataSize = p0->m_dwLinearSize; Dst.pData = p0->m_pbData;

        char Times[160]; m_GPU.getStartupTimes(Times, sizeof(Times));
        LogMessage(msg_type::INFO, std::format("GPU start-up: {}; the whole GPU encode {:.0f} ms", Times, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tEncode).count()));
        return true;
    }

    //---------------------------------------------------------------------------------------------

    // A tangent normal map's channels as its compression wants them, on every mip and face (after the mips: they need the xyz normal)
    //   BC3: x in A, y in G (R = 1, B = 0)      BC5: x and y in G and R (B = A = 0)
    void PackNormalChannels( xbitmap& Bitmap ) const
    {
        if (m_Descriptor.m_UsageType != xtexture_rsc::usage_type::TANGENT_NORMAL) return;
        const bool bBC3 = m_Descriptor.m_Compression == xtexture_rsc::compression_format::RGBA_BC3_A8;
        const bool bBC5 = m_Descriptor.m_Compression == xtexture_rsc::compression_format::RG_BC5;
        if (!bBC3 && !bBC5) return;

        for (int Face = 0; Face < static_cast<int>(Bitmap.getFaceCount()); ++Face)
        for (int Mip = 0; Mip < Bitmap.getMipCount(); ++Mip)
        for (auto& E : Bitmap.getMip<xcolori>(Mip, Face))
        {
            const auto O = E;
            if (bBC3) { E.m_R = 0xff; E.m_G = O.m_G; E.m_B = 0; E.m_A = O.m_R; }
            else      { E.m_R = O.m_G; E.m_G = O.m_R; E.m_B = 0; E.m_A = 0;    }
        }
    }

    //---------------------------------------------------------------------------------------------

    void LoadImageByCompressonator( const std::wstring_view FilePath, xbitmap& Bitmap )
    {
        //
        // Function to convert CMP_MipSet to CMP_Texture
        //
        constexpr auto ConvertMipSetToTexture = [](const CMP_MipSet & mipSetIn, CMP_Texture & texture)
        {
            // Assuming the topmost mip level (level 0)
            auto mipLevel = mipSetIn.m_pMipLevelTable[0];

            texture.dwSize      = sizeof(CMP_Texture);
            texture.dwWidth     = mipSetIn.m_nWidth;
            texture.dwHeight    = mipSetIn.m_nHeight;
            texture.format      = mipSetIn.m_format;
            texture.dwDataSize  = mipLevel->m_dwLinearSize;
            texture.pData       = new CMP_BYTE[texture.dwDataSize];
            std::memcpy(texture.pData, mipLevel->m_pbData, texture.dwDataSize);
        };

        //
        // DecompressTexture
        //
        constexpr auto DecompressTexture = []( CMP_Texture& texture)
        {
            CMP_Texture decompressedTexture {};
            decompressedTexture.dwSize   = sizeof(CMP_Texture);
            decompressedTexture.format   = CMP_FORMAT_ARGB_8888;
            decompressedTexture.dwWidth  = texture.dwWidth;
            decompressedTexture.dwHeight = texture.dwHeight;
            decompressedTexture.dwDataSize = 4 * texture.dwWidth * texture.dwHeight;
            decompressedTexture.pData    = new CMP_BYTE[decompressedTexture.dwDataSize];

            if (auto result = CMP_ConvertTexture(&texture, &decompressedTexture, nullptr, nullptr); result != CMP_OK)
                return false;

            std::swap(texture, decompressedTexture);
            delete[] decompressedTexture.pData;
            return true;
        };

        //
        // load image file
        //
        CMP_MipSet MipSetIn {};
        if (auto result = CMP_LoadTexture(xstrtool::To(FilePath).c_str(), &MipSetIn); result != CMP_OK)
        {
            throw(std::runtime_error(std::format("Unable to load image file. [BROKEN_LINK] {}", xstrtool::UTF16ToUTF8(FilePath) )));
        }

        //
        // Convert it to a freendly format for the compiler
        //
        CMP_Texture Texture {};
        ConvertMipSetToTexture(MipSetIn, Texture);
        if ( DecompressTexture(Texture) == false )
        {
            throw(std::runtime_error(std::format("Failed to the image unable to decompress the texture {}", xstrtool::UTF16ToUTF8(FilePath) )));
        }

        //
        // Convert to xbitmap
        //
        Bitmap.CreateBitmap(Texture.dwWidth, Texture.dwHeight);
        std::memcpy(Bitmap.getMip<std::byte>(0).data(), Texture.pData, Texture.dwDataSize);

        //
        // Free the memory and call it a day...
        //
        delete[] Texture.pData;
        CMP_FreeMipSet(&MipSetIn);
    }

    //---------------------------------------------------------------------------------------------

    void LoadTexture( xbitmap& Bitmap, const std::wstring_view FilePath )
    {
        // TIFF (.tif matches .tiff too) and DNG through xbmp tools (tinydng)
        if (   xstrtool::findI(FilePath, L".tif") != std::string::npos
            || xstrtool::findI(FilePath, L".dng") != std::string::npos )
        {
            if (auto Err = m_Descriptor.m_UsageType == xtexture_rsc::usage_type::HDR_COLOR
                         ? xbmp::tools::loader::LoadHDRTIFFImage(Bitmap, FilePath)
                         : xbmp::tools::loader::LoadTIFFImage(Bitmap, FilePath); Err)
                throw(std::runtime_error(std::format("{}, [BROKEN_LINK] {}", Err.getMessage(), xstrtool::UTF16ToUTF8(FilePath) )));
        }
        // let xbmp tools deal with the common formats
        else if (   xstrtool::findI(FilePath, L".jpeg") != std::string::npos
            || xstrtool::findI(FilePath, L".jpg")  != std::string::npos
            || xstrtool::findI(FilePath, L".tga")  != std::string::npos
            || xstrtool::findI(FilePath, L".png")  != std::string::npos
            || xstrtool::findI(FilePath, L".bmp")  != std::string::npos
            || xstrtool::findI(FilePath, L".psd")  != std::string::npos
            || xstrtool::findI(FilePath, L".hdr")  != std::string::npos
            || xstrtool::findI(FilePath, L".exr")  != std::string::npos )
        {
            if ( m_Descriptor.m_UsageType == xtexture_rsc::usage_type::HDR_COLOR )
            {
                if (xstrtool::findI(FilePath, L".exr") != std::string::npos )
                {
                    if (auto Err = xbmp::tools::loader::LoadHDREXRImage(Bitmap, FilePath); Err)
                        throw(std::runtime_error(std::format("{}, [BROKEN_LINK] {}", Err.getMessage(), xstrtool::UTF16ToUTF8(FilePath) )));
                }
                else 
                {
                    if (auto Err = xbmp::tools::loader::LoadHDRSTDImage(Bitmap, FilePath); Err)
                        throw(std::runtime_error(std::format("{}, [BROKEN_LINK] {}", Err.getMessage(), xstrtool::UTF16ToUTF8(FilePath) )));
                }
            }
            else
            {
                if (xstrtool::findI(FilePath, L".exr") != std::string::npos )
                {
                    if (auto Err = xbmp::tools::loader::LoadEXRImage(Bitmap, FilePath); Err)
                        throw(std::runtime_error(std::format("{}, [BROKEN_LINK] {}", Err.getMessage(), xstrtool::UTF16ToUTF8(FilePath) )));
                }
                else
                {
                    if (auto Err = xbmp::tools::loader::LoadSTDImage(Bitmap, FilePath); Err)
                        throw(std::runtime_error(std::format("{}, [BROKEN_LINK] {}", Err.getMessage(), xstrtool::UTF16ToUTF8(FilePath) )));
                }
            }
        }
        else
        {
            // Let Compressonator deal with all other formats...
            LoadImageByCompressonator(FilePath, Bitmap);
        }
    }

    //---------------------------------------------------------------------------------------------

    void DumpAllFileNamesIntoHash()
    {
        auto AddTexture = [&]( std::wstring& Str)
        {
            //
            // Let first clean the path for the textures...
            //
            if ( auto i = xstrtool::findI(Str, L".lion_project"); i != std::string::npos )
            {
                Str = Str.substr(i + 14);
            }
            else if ( i = xstrtool::findI(Str, L".lion_library"); i != std::string::npos )
            {
                Str = Str.substr(i + 15);
            }
            
            //
            // Then we can add to the hash
            //
            if (auto P = m_BitmapHash.find(Str); P != m_BitmapHash.end())
            {
                LogMessage( msg_type::WARNING, std::format(L"You have duplicated file names ({})", Str ) );
            }
            else
            {
                m_BitmapHash[Str] = -1;

                // Add string to our dependency list...
                m_Dependencies.m_Assets.push_back(Str);
            }
        };

        std::visit( [&]<typename T>( T& Input )
        {
            if constexpr( std::is_same_v<T, xtexture_rsc::single_input> )
            {
                m_bCubeMap = false;
                m_HasMixes = false;
                AddTexture(Input.m_FileName);
            }
            else if constexpr (std::is_same_v<T, xtexture_rsc::single_input_array>)
            {
                m_bCubeMap = false;
                m_HasMixes = false;
                for( auto& E : Input.m_FileNameList )
                {
                    AddTexture(E);
                }
            }
            else if constexpr (std::is_same_v<T, xtexture_rsc::mix_source>)
            {
                m_bCubeMap = false;
                m_HasMixes = true;
                for ( auto& E : Input.m_Inputs )
                {
                    if (E.m_CopyFrom != xtexture_rsc::compositing_from::CUSTOM_CONSTANT)
                        AddTexture(E.m_FileName);
                }
            }
            else if constexpr (std::is_same_v<T, xtexture_rsc::mix_source_array>)
            {
                m_bCubeMap = false;
                m_HasMixes = true;
                
                for (auto& L : Input.m_MixSourceList)
                    for (auto& E : L.m_Inputs )
                    {
                        if (E.m_CopyFrom != xtexture_rsc::compositing_from::CUSTOM_CONSTANT)
                            AddTexture(E.m_FileName);
                    }
            }
            else if constexpr (std::is_same_v<T, xtexture_rsc::cube_input>)
            {
                m_bCubeMap = true;
                m_HasMixes = false;
                AddTexture(Input.m_FileNameRight);
                AddTexture(Input.m_FileNameLeft);
                AddTexture(Input.m_FileNameUp);
                AddTexture(Input.m_FileNameDown);
                AddTexture(Input.m_FileNameForward);
                AddTexture(Input.m_FileNameBack);
            }
            else if constexpr (std::is_same_v<T, xtexture_rsc::cube_input_array>)
            {
                m_bCubeMap = true;
                m_HasMixes = false;
                for (auto& E : Input.m_CubeInputArray )
                {
                    AddTexture(E.m_FileNameRight);
                    AddTexture(E.m_FileNameLeft);
                    AddTexture(E.m_FileNameUp);
                    AddTexture(E.m_FileNameDown);
                    AddTexture(E.m_FileNameForward);
                    AddTexture(E.m_FileNameBack);
                }
            }
            else if constexpr (std::is_same_v<T, xtexture_rsc::cube_input_mix>)
            {
                m_bCubeMap = true;
                m_HasMixes = true;
                auto HandleMix = [&](xtexture_rsc::mix_source& MixSrc )
                {
                    for (auto& E : MixSrc.m_Inputs)
                        if (E.m_CopyFrom != xtexture_rsc::compositing_from::CUSTOM_CONSTANT)
                            AddTexture(E.m_FileName);
                };

                HandleMix(Input.m_Right);
                HandleMix(Input.m_Left);
                HandleMix(Input.m_Up);
                HandleMix(Input.m_Down);
                HandleMix(Input.m_Forward);
                HandleMix(Input.m_Back);
            }
            else if constexpr (std::is_same_v<T, xtexture_rsc::cube_input_mix_array>)
            {
                m_bCubeMap = true;
                m_HasMixes = true;
                auto HandleMix = [&](xtexture_rsc::mix_source& MixSrc )
                {
                    for (auto& E : MixSrc.m_Inputs)
                        if (E.m_CopyFrom != xtexture_rsc::compositing_from::CUSTOM_CONSTANT)
                            AddTexture(E.m_FileName);
                };

                for( auto& E : Input.m_CubeMixArray )
                {
                    HandleMix(E.m_Right);
                    HandleMix(E.m_Left);
                    HandleMix(E.m_Up);
                    HandleMix(E.m_Down);
                    HandleMix(E.m_Forward);
                    HandleMix(E.m_Back);
                }
            }
            else
            {
                assert(false);
            }

        }, m_Descriptor.m_InputVariant );
    }

    //---------------------------------------------------------------------------------------------

    void StandardizeBitmap( xbitmap& Bitmap )
    {
        //
        // Set all the wrapping properly
        //
        auto SetTheRightWrapMode = [&]()
        {
            static constexpr auto Table = []() consteval
            {
                std::array<xbitmap::wrap_mode, (int)xtexture_rsc::wrap_type::ENUM_COUNT > WrapTable = { xbitmap::wrap_mode::ENUM_COUNT };

                WrapTable[(int)xtexture_rsc::wrap_type::CLAMP_TO_EDGE]  = xbitmap::wrap_mode::CLAMP_TO_EDGE;
                WrapTable[(int)xtexture_rsc::wrap_type::WRAP]           = xbitmap::wrap_mode::WRAP;
                WrapTable[(int)xtexture_rsc::wrap_type::MIRROR]         = xbitmap::wrap_mode::MIRROR;

                return WrapTable;
            }();

            Bitmap.setUWrapMode( Table[(int)m_Descriptor.m_UWrap] );
            Bitmap.setVWrapMode( Table[(int)m_Descriptor.m_VWrap] );
        };

        //
        // Let us handle the trivial case...
        //
        if ( m_Descriptor.m_UsageType == xtexture_rsc::usage_type::HDR_COLOR )
        {
            if (Bitmap.getFormat() == xbitmap::format::R32G32B32A32_FLOAT)
            {
                // Make sure it has the right wrap mode
                SetTheRightWrapMode();
                return;
            }
        }
        else
        {
            if (Bitmap.getFormat() == xbitmap::format::R8G8B8A8)
            {
                // Make sure it has the right wrap mode
                SetTheRightWrapMode();
                return;
            }
        }

        //
        // Handle official conversions...
        //
        if (m_Descriptor.m_UsageType == xtexture_rsc::usage_type::HDR_COLOR)
        {
            if( Bitmap.getFormat() != xbitmap::format::R8G8B8 
             && Bitmap.getFormat() != xbitmap::format::R5G6B5
             && Bitmap.getFormat() != xbitmap::format::R32G32B32_FLOAT)
                throw(std::runtime_error("Source texture has a strange format"));

            const auto  nPixels      = Bitmap.getHeight() * Bitmap.getWidth();
            const auto  FaceSize     = nPixels * 4;
            const auto  DataSize     = 1 + FaceSize;
            auto        Data         = std::make_unique<float[]>(DataSize);
            auto*       pData        = &Data[1];

            Data[0] = 0;

            if ( Bitmap.getFormat() == xbitmap::format::R32G32B32_FLOAT )
            {
                const auto* pBitmapData  = Bitmap.getMip<float>(0).data();

                // Copy all the pixels over
                for( auto i=0u; i<nPixels; ++i)
                {
                    // R
                    *pData = *pBitmapData;
                    pData++; pBitmapData++;

                    // G
                    *pData = *pBitmapData;
                    pData++; pBitmapData++;

                    // B
                    *pData = *pBitmapData;
                    pData++; pBitmapData++;

                    // A
                    *pData = 1;
                    pData++;
                }
            }
            else
            {
                //
                // Integer conversions to float
                //
                const auto          ColorFmt        = xcolor::format{ static_cast<xcolor::format::type>(Bitmap.getFormat()) };
                const auto&         Descriptor      = ColorFmt.getDescriptor();
                const auto          BytesPerPixel   = Descriptor.m_TB / 8;
                const std::byte*    pBitmapData     = Bitmap.getMip<std::byte>(0).data();

                for (auto i = 0u; i < nPixels; ++i)
                {
                    const std::uint32_t D       = *reinterpret_cast<const std::uint32_t*>(pBitmapData);
                    const auto          Color   = xcolori{ D, ColorFmt };

                    *pData = static_cast<float>(Color.m_R) / 0xff;
                    pData++;

                    *pData = static_cast<float>(Color.m_G) / 0xff;
                    pData++;

                    *pData = static_cast<float>(Color.m_B) / 0xff;
                    pData++;

                    *pData = static_cast<float>(Color.m_A) / 0xff;
                    pData++;

                    pBitmapData += BytesPerPixel;
                }
            }

            //
            // Setup the bitmap
            //
            Bitmap.setup
            ( Bitmap.getWidth()
            , Bitmap.getHeight()
            , xbitmap::format::R32G32B32A32_FLOAT
            , sizeof(float) * FaceSize
            , { reinterpret_cast<std::byte*>(Data.release()), sizeof(float) * DataSize }
            , true
            , 1
            , 1
            );
        }
        else
        {
            if( Bitmap.getFormat() != xbitmap::format::R8G8B8 
             && Bitmap.getFormat() != xbitmap::format::R5G6B5
             && Bitmap.getFormat() != xbitmap::format::R8)
                throw(std::runtime_error("Source texture has a strange format"));

            const auto          nPixels         = Bitmap.getHeight() * Bitmap.getWidth();
            const auto          ColorFmt        = xcolor::format{ static_cast<xcolor::format::type>(Bitmap.getFormat()) };
            const auto&         Descriptor      = ColorFmt.getDescriptor();
            const auto          BytesPerPixel   = Descriptor.m_TB / 8;
            const std::byte*    pBitmapData     = Bitmap.getMip<std::byte>(0).data();
            auto                Data            = std::make_unique<xcolori[]>( 1 + nPixels);
            auto*               pData           = &Data[1];

            Data[0].m_Value = 0;

            // A grey picture (one channel, R8: a grey-only PNG, JPG or TGA) is grey in all three channels - not red with no green or blue, which
            // is what reading its one channel as R gave (2026-12-31: a grey colour picture drew red). Data maps read R alone, which is unchanged
            const bool bGrey = Bitmap.getFormat() == xbitmap::format::R8;
            for (auto i = 0u; i < nPixels; ++i)
            {
                if (bGrey)
                {
                    const auto v = static_cast<std::uint8_t>(*pBitmapData);
                    pData->m_R = pData->m_G = pData->m_B = v; pData->m_A = 0xff;
                }
                else
                {
                    std::uint32_t D = 0;
                    std::memcpy(&D, pBitmapData, BytesPerPixel);      // (only this pixel's bytes: a 4-byte read ran past the last pixel)
                    *pData = xcolori{ D, ColorFmt };
                }

                pData++;
                pBitmapData += BytesPerPixel;
            }   

            //
            // Setup the bitmap again
            //
            Bitmap.setup
            ( Bitmap.getWidth()
            , Bitmap.getHeight()
            , xbitmap::format::R8G8B8A8
            , sizeof(xcolori) * nPixels
            , { reinterpret_cast<std::byte*>(Data.release()), sizeof(xcolori) * (1 + nPixels) }
            , true
            , 1
            , 1
            );
        }

        //
        // Make sure it has the right wrap mode
        //
        SetTheRightWrapMode();
    }

    //---------------------------------------------------------------------------------------------

    void LoopThrowTheHashAndLoadImages()
    {
        m_Bitmaps.resize(m_BitmapHash.size());

        int Index  = 0;
        int Width  = 0;
        int Height = 0;
        for (auto& [FileName, BitmapIndex] : m_BitmapHash)
        {
            BitmapIndex = Index++;
            LoadTexture(m_Bitmaps[BitmapIndex], std::format(L"{}/{}", m_ProjectPaths.m_Project, FileName));

            if (BitmapIndex == 0 )
            {
                Width  = m_Bitmaps[BitmapIndex].getWidth();
                Height = m_Bitmaps[BitmapIndex].getHeight();

                if ( (Width%4) != 0 )
                {
                    LogMessage( msg_type::WARNING, std::format(L"Input Texture: [{}] Width is not a multiple of 4", FileName) );
                }

                if ( (Height%4)!= 0)
                {
                    LogMessage(msg_type::WARNING, std::format(L"Input Texture: [%s] Height is not a multiple of 4", FileName));
                }
            }
            else
            {
                // (a mix of maps of different sizes is resized below, to the largest)
                if (!m_HasMixes && (Width != m_Bitmaps[BitmapIndex].getWidth() || Height != m_Bitmaps[BitmapIndex].getHeight()))
                    throw std::runtime_error(std::format("Input Texture: [{}] All textures should be the same size", xstrtool::UTF16ToUTF8(FileName) ));
            }

            //
            // Make sure to convert all textures to the same format... RGBA
            //
            StandardizeBitmap(m_Bitmaps[BitmapIndex]);
        }

        //
        // The maps of a mix (a model's occlusion, roughness and metalness are often not the same size) are all brought to the largest one
        //
        if (m_HasMixes && m_Bitmaps.size() > 1)
        {
            int MaxWidth = 0, MaxHeight = 0;
            for (auto& B : m_Bitmaps) { MaxWidth = std::max<int>(MaxWidth, B.getWidth()); MaxHeight = std::max<int>(MaxHeight, B.getHeight()); }
            for (auto& [FileName, BitmapIndex] : m_BitmapHash)
            {
                auto& B = m_Bitmaps[BitmapIndex];
                if (B.getWidth() == MaxWidth && B.getHeight() == MaxHeight) continue;
                if (B.getFormat() != xbitmap::format::R8G8B8A8)
                    throw std::runtime_error(std::format("Input Texture: [{}] All textures should be the same size", xstrtool::UTF16ToUTF8(FileName)));

                LogMessage(msg_type::INFO, std::format(L"Input Texture: [{}] is {}x{}, resized to {}x{} to mix with the others", FileName, B.getWidth(), B.getHeight(), MaxWidth, MaxHeight));
                const int  SW = B.getWidth(), SH = B.getHeight();
                const auto Pixels = B.getMip<xcolori>(0);
                auto       Data   = std::make_unique<xcolori[]>(1 + static_cast<std::size_t>(MaxWidth) * MaxHeight);
                Data[0].m_Value = 0;
                for (int y = 0; y < MaxHeight; ++y)
                {
                    const float fy = std::max((y + 0.5f) * SH / MaxHeight - 0.5f, 0.0f);
                    const int   y0 = std::min(static_cast<int>(fy), SH - 1), y1 = std::min(y0 + 1, SH - 1);
                    const float ty = fy - y0;
                    for (int x = 0; x < MaxWidth; ++x)
                    {
                        const float fx = std::max((x + 0.5f) * SW / MaxWidth - 0.5f, 0.0f);
                        const int   x0 = std::min(static_cast<int>(fx), SW - 1), x1 = std::min(x0 + 1, SW - 1);
                        const float tx = fx - x0;
                        const auto  Blend = [&](auto Channel)
                        {
                            const float Top    = Channel(Pixels[y0 * SW + x0]) * (1 - tx) + Channel(Pixels[y0 * SW + x1]) * tx;
                            const float Bottom = Channel(Pixels[y1 * SW + x0]) * (1 - tx) + Channel(Pixels[y1 * SW + x1]) * tx;
                            return static_cast<std::uint8_t>(std::clamp(Top * (1 - ty) + Bottom * ty + 0.5f, 0.0f, 255.0f));
                        };
                        auto& D = Data[1 + static_cast<std::size_t>(y) * MaxWidth + x];
                        D.m_R = Blend([](const xcolori& C) { return float(C.m_R); });
                        D.m_G = Blend([](const xcolori& C) { return float(C.m_G); });
                        D.m_B = Blend([](const xcolori& C) { return float(C.m_B); });
                        D.m_A = Blend([](const xcolori& C) { return float(C.m_A); });
                    }
                }

                const auto nPixels = static_cast<std::size_t>(MaxWidth) * MaxHeight;
                B.setup
                ( MaxWidth
                , MaxHeight
                , xbitmap::format::R8G8B8A8
                , sizeof(xcolori) * nPixels
                , { reinterpret_cast<std::byte*>(Data.release()), sizeof(xcolori) * (1 + nPixels) }
                , true
                , 1
                , 1
                );
                StandardizeBitmap(B);      // (the wrap modes)
            }
        }
    }

    //---------------------------------------------------------------------------------------------

    void CollapseMixes()
    {
        std::vector<xbitmap>  MixedBitmaps;

        auto HandleMix = [&](xbitmap& Dest, const xtexture_rsc::mix_source& MixSrc)
        {

            //
            // Prepare the destination bitmap: the size of the first source; a mix of constants only has no source - a 4x4 bitmap
            //
            const int Width  = m_Bitmaps.empty() ? 4 : m_Bitmaps[0].getWidth();
            const int Height = m_Bitmaps.empty() ? 4 : m_Bitmaps[0].getHeight();
            if (m_Descriptor.m_UsageType == xtexture_rsc::usage_type::HDR_COLOR)
            {
                auto faceSize = sizeof(xmath::fvec4) * Width * Height;
                auto datasize  = faceSize + sizeof(std::uint32_t);
                auto pdata     = new std::byte[datasize];
                pdata[0] = pdata[1] = pdata[2] = pdata[3] = std::byte{0u};

                Dest.setup
                ( Width
                , Height
                , xbitmap::format::R32G32B32A32_FLOAT
                , faceSize
                , { pdata, datasize }
                , true
                , 1
                , 1
                );
            }
            else
            {
                Dest.CreateBitmap(Width, Height);
            }
            
            //
            // Do the actual mixing...
            //
            auto Mixing = [&]<typename T_COLOR>(T_COLOR*)
            {
                for (auto& E : MixSrc.m_Inputs)
                {
                    if (E.m_CopyFrom == xtexture_rsc::compositing_from::CUSTOM_CONSTANT)
                    {
                        for (int y = 0, end_y = Dest.getHeight(); y < end_y; ++y)
                        for (int x = 0, end_x = Dest.getWidth(); x < end_x; ++x)
                        {
                            T_COLOR D = Dest.getMip<T_COLOR>(0)[y * Dest.getWidth() + x];
                            T_COLOR S = std::array{ E.m_Constant, E.m_Constant, E.m_Constant, E.m_Constant };

                                 if (E.m_CopyTo == xtexture_rsc::compositing_to::RGBA) { D.m_R = S.m_R; D.m_G = S.m_G; D.m_B = S.m_B; D.m_A = S.m_A; }
                            else if (E.m_CopyTo == xtexture_rsc::compositing_to::RGB)  { D.m_R = S.m_R; D.m_G = S.m_G; D.m_B = S.m_B; }
                            else if (E.m_CopyTo == xtexture_rsc::compositing_to::R)      D.m_R = S.m_R;
                            else if (E.m_CopyTo == xtexture_rsc::compositing_to::G)      D.m_G = S.m_G;
                            else if (E.m_CopyTo == xtexture_rsc::compositing_to::B)      D.m_B = S.m_B;
                            else if (E.m_CopyTo == xtexture_rsc::compositing_to::A)      D.m_A = S.m_A;

                            Dest.getMip<T_COLOR>(0)[y * Dest.getWidth() + x] = D;
                        }
                    }
                    else
                    {
                        xbitmap& Src = m_Bitmaps[ m_BitmapHash[E.m_FileName] ];

                        for (int y = 0, end_y = Src.getHeight(); y < end_y; ++y)
                        for (int x = 0, end_x = Src.getWidth();  x < end_x; ++x)
                        {
                                  T_COLOR D = Dest.getMip<T_COLOR>(0)[y * Src.getWidth() + x];
                                  T_COLOR S = Src.getMip<T_COLOR>(0) [y * Src.getWidth() + x];
                            if (E.m_bInvert)
                            {
                                const auto One = [](auto V) { using V_t = decltype(V); if constexpr (std::is_floating_point_v<V_t>) return static_cast<V_t>(1) - V; else return static_cast<V_t>(std::numeric_limits<V_t>::max() - V); };
                                S.m_R = One(S.m_R); S.m_G = One(S.m_G); S.m_B = One(S.m_B); S.m_A = One(S.m_A);
                            }

                            if (E.m_CopyFrom == xtexture_rsc::compositing_from::A)
                            {
                                     if (E.m_CopyTo == xtexture_rsc::compositing_to::R) D.m_R = S.m_A;
                                else if (E.m_CopyTo == xtexture_rsc::compositing_to::G) D.m_G = S.m_A;
                                else if (E.m_CopyTo == xtexture_rsc::compositing_to::B) D.m_B = S.m_A;
                                else if (E.m_CopyTo == xtexture_rsc::compositing_to::A) D.m_A = S.m_A;
                                else if (E.m_CopyTo == xtexture_rsc::compositing_to::RGB)  { D.m_R = S.m_A; D.m_G = S.m_A; D.m_B = S.m_A; }
                                else if (E.m_CopyTo == xtexture_rsc::compositing_to::RGBA) { D.m_R = S.m_A; D.m_G = S.m_A; D.m_B = S.m_A; D.m_A = S.m_A; }
                            }
                            else if (E.m_CopyFrom == xtexture_rsc::compositing_from::R)
                            {
                                     if (E.m_CopyTo == xtexture_rsc::compositing_to::R) D.m_R = S.m_R;
                                else if (E.m_CopyTo == xtexture_rsc::compositing_to::G) D.m_G = S.m_R;
                                else if (E.m_CopyTo == xtexture_rsc::compositing_to::B) D.m_B = S.m_R;
                                else if (E.m_CopyTo == xtexture_rsc::compositing_to::A) D.m_A = S.m_R;
                                else if (E.m_CopyTo == xtexture_rsc::compositing_to::RGB) {  D.m_R = S.m_R; D.m_G = S.m_R; D.m_B = S.m_R; }
                                else if (E.m_CopyTo == xtexture_rsc::compositing_to::RGBA) { D.m_R = S.m_R; D.m_G = S.m_R; D.m_B = S.m_R; D.m_A = S.m_R; }
                            }
                            else if (E.m_CopyFrom == xtexture_rsc::compositing_from::G)
                            {
                                     if (E.m_CopyTo == xtexture_rsc::compositing_to::R) D.m_R = S.m_G;
                                else if (E.m_CopyTo == xtexture_rsc::compositing_to::G) D.m_G = S.m_G;
                                else if (E.m_CopyTo == xtexture_rsc::compositing_to::B) D.m_B = S.m_G;
                                else if (E.m_CopyTo == xtexture_rsc::compositing_to::A) D.m_A = S.m_G;
                                else if (E.m_CopyTo == xtexture_rsc::compositing_to::RGB) { D.m_R = S.m_G; D.m_G = S.m_G; D.m_B = S.m_G; }
                                else if (E.m_CopyTo == xtexture_rsc::compositing_to::RGBA) { D.m_R = S.m_G; D.m_G = S.m_G; D.m_B = S.m_G; D.m_A = S.m_G; }
                            }
                            else if (E.m_CopyFrom == xtexture_rsc::compositing_from::B)
                            {
                                     if (E.m_CopyTo == xtexture_rsc::compositing_to::R) D.m_R = S.m_B;
                                else if (E.m_CopyTo == xtexture_rsc::compositing_to::G) D.m_G = S.m_B;
                                else if (E.m_CopyTo == xtexture_rsc::compositing_to::B) D.m_B = S.m_B;
                                else if (E.m_CopyTo == xtexture_rsc::compositing_to::A) D.m_A = S.m_B;
                                else if (E.m_CopyTo == xtexture_rsc::compositing_to::RGB)  { D.m_R = S.m_B; D.m_G = S.m_B; D.m_B = S.m_B; }
                                else if (E.m_CopyTo == xtexture_rsc::compositing_to::RGBA) { D.m_R = S.m_B; D.m_G = S.m_B; D.m_B = S.m_B; D.m_A = S.m_B; }
                            }
                            else if (E.m_CopyFrom == xtexture_rsc::compositing_from::RGBA)
                            {
                                     if (E.m_CopyTo == xtexture_rsc::compositing_to::RGB)  { D.m_R = S.m_R; D.m_G = S.m_G; D.m_B = S.m_B; }
                                else if (E.m_CopyTo == xtexture_rsc::compositing_to::RGBA) { D.m_R = S.m_R; D.m_G = S.m_G; D.m_B = S.m_B; D.m_A = S.m_A; }
                                else if (E.m_CopyTo == xtexture_rsc::compositing_to::R) D.m_R = S.m_R;
                                else if (E.m_CopyTo == xtexture_rsc::compositing_to::G) D.m_G = S.m_G;
                                else if (E.m_CopyTo == xtexture_rsc::compositing_to::B) D.m_B = S.m_B;
                                else if (E.m_CopyTo == xtexture_rsc::compositing_to::A) D.m_A = S.m_A;
                                else assert(false);
                            }
                            else if (E.m_CopyFrom == xtexture_rsc::compositing_from::RGB)
                            {
                                     if (E.m_CopyTo == xtexture_rsc::compositing_to::RGBA) { D.m_R = S.m_R; D.m_G = S.m_G; D.m_B = S.m_B; D.setAlpha(1.0f); }
                                else if (E.m_CopyTo == xtexture_rsc::compositing_to::RGB)  { D.m_R = S.m_R; D.m_G = S.m_G; D.m_B = S.m_B; }
                                else if (E.m_CopyTo == xtexture_rsc::compositing_to::R) D.m_R = S.m_R;
                                else if (E.m_CopyTo == xtexture_rsc::compositing_to::G) D.m_G = S.m_G;
                                else if (E.m_CopyTo == xtexture_rsc::compositing_to::B) D.m_B = S.m_B;
                                else throw(std::runtime_error("It does not have alpha information to copy from"));
                            }
                            else
                            {
                                assert(false);
                            }

                            //
                            // Set the destination pixel
                            //
                            Dest.getMip<T_COLOR>(0)[y * Src.getWidth() + x] = D;
                        }
                    }
                }
            };

           if( m_Descriptor.m_UsageType == xtexture_rsc::usage_type::HDR_COLOR) Mixing((xcolorf*)nullptr);
           else                                                                 Mixing((xcolori*)nullptr);
            
        };

        std::visit([&]<typename T>(T & Input)
        {
            if constexpr (std::is_same_v<T, xtexture_rsc::single_input>)
            {
                // Nothing to do...
            }
            else if constexpr (std::is_same_v<T, xtexture_rsc::single_input_array>)
            {
                // Nothing to do...
            }
            else if constexpr (std::is_same_v<T, xtexture_rsc::mix_source>)
            {
                MixedBitmaps.resize(1);
                HandleMix(MixedBitmaps[0], Input);
            }
            else if constexpr (std::is_same_v<T, xtexture_rsc::mix_source_array>)
            {
                MixedBitmaps.resize(Input.m_MixSourceList.size());
                int Index = 0;
                for (auto& A : Input.m_MixSourceList)
                    HandleMix(MixedBitmaps[Index++], A);
            }
            else if constexpr (std::is_same_v<T, xtexture_rsc::cube_input>)
            {
                // Nothing to do...
            }
            else if constexpr (std::is_same_v<T, xtexture_rsc::cube_input_array>)
            {
                // Nothing to do...
            }
            else if constexpr (std::is_same_v<T, xtexture_rsc::cube_input_mix>)
            {
                MixedBitmaps.resize(6);
                HandleMix(MixedBitmaps[0], Input.m_Right);
                HandleMix(MixedBitmaps[1], Input.m_Left);
                HandleMix(MixedBitmaps[2], Input.m_Up);
                HandleMix(MixedBitmaps[3], Input.m_Down);
                HandleMix(MixedBitmaps[4], Input.m_Forward);
                HandleMix(MixedBitmaps[5], Input.m_Back);
            }
            else if constexpr (std::is_same_v<T, xtexture_rsc::cube_input_mix_array>)
            {
                MixedBitmaps.resize(6 * Input.m_CubeMixArray.size() );
                int Index = 0;
                for (auto& E : Input.m_CubeMixArray)
                {
                    HandleMix(MixedBitmaps[Index++], E.m_Right);
                    HandleMix(MixedBitmaps[Index++], E.m_Left);
                    HandleMix(MixedBitmaps[Index++], E.m_Up);
                    HandleMix(MixedBitmaps[Index++], E.m_Down);
                    HandleMix(MixedBitmaps[Index++], E.m_Forward);
                    HandleMix(MixedBitmaps[Index++], E.m_Back);
                }
            }
            else
            {
                assert(false);
            }

        }, m_Descriptor.m_InputVariant);

        // We are overriding all the bitmaps with the final bitmaps
        m_Bitmaps = std::move(MixedBitmaps);
    }

    //---------------------------------------------------------------------------------------------

    void UseCrunch( void )
    {
        constexpr static auto TableConvertFormat = []() consteval ->auto
            {
                std::array< crn_format, static_cast<std::int32_t>(xtexture_rsc::compression_format::count_v) > Array = { crn_format::cCRNFmtInvalid };

                Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RGB_BC1)]     = crn_format::cCRNFmtDXT1;
                Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RGBA_BC1_A1)] = crn_format::cCRNFmtDXT1;
                Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RGBA_BC3_A8)] = crn_format::cCRNFmtDXT3;

                return Array;
            }();

        // Crunch the image data and return a pointer to the crunched result array
        crn_comp_params Params;
        Params.clear();

        Params.m_dxt1a_alpha_threshold = m_Descriptor.m_AlphaThreshold;

        Params.m_alpha_component = ( m_Descriptor.m_Compression == xtexture_rsc::compression_format::RGBA_BC1_A1 
                                  || m_Descriptor.m_Compression == xtexture_rsc::compression_format::RGBA_BC3_A8)
                                   && m_Descriptor.hasAlpha() ? 3 : 0;
        Params.m_format          = TableConvertFormat[static_cast<std::int32_t>(m_Descriptor.m_Compression)];

        if ( Params.m_format == crn_format::cCRNFmtInvalid )
            throw(std::runtime_error("The compiler can not handle the specified compression format"));

        float Scalar;
             if (m_OptimizationType == xresource_pipeline::compiler::base::optimization_type::O0) Scalar = 0.0f;
        else if (m_OptimizationType == xresource_pipeline::compiler::base::optimization_type::O1) Scalar = m_Descriptor.m_Quality;
        else if (m_OptimizationType == xresource_pipeline::compiler::base::optimization_type::Oz) Scalar = 1.0f;
        else Scalar = m_Descriptor.m_Quality;

             if (Scalar == 0.0f)  Params.m_dxt_quality = crn_dxt_quality::cCRNDXTQualitySuperFast;
        else if (Scalar <= 0.3f)  Params.m_dxt_quality = crn_dxt_quality::cCRNDXTQualityFast;
        else if (Scalar <= 0.7f)  Params.m_dxt_quality = crn_dxt_quality::cCRNDXTQualityNormal;
        else if (Scalar <= 0.8f)  Params.m_dxt_quality = crn_dxt_quality::cCRNDXTQualityBetter;
        else if (Scalar <= 0.9f)  Params.m_dxt_quality = crn_dxt_quality::cCRNDXTQualityUber;
        else Params.m_dxt_quality = crn_dxt_quality::cCRNDXTQualityUber;


        Params.m_width                  = m_Bitmaps[0].getWidth();
        Params.m_height                 = m_Bitmaps[0].getHeight();
        Params.m_file_type              = crn_file_type::cCRNFileTypeDDS;
        Params.m_num_helper_threads     = std::min( static_cast<std::uint32_t>(cCRNMaxHelperThreads), static_cast<std::uint32_t>(getThreadCount() - 1) );     // helpers besides this thread (-THREADS)
        crnlib::g_number_of_processors  = Params.m_num_helper_threads;


        Params.m_faces = static_cast<std::uint32_t>(m_Bitmaps.size());
        for (int i = 0; i < m_Bitmaps.size(); ++i)
        {
            Params.m_pImages[i][0] = m_Bitmaps[i].getMip<std::uint32_t>(0).data();
        }

        // If we are doing colors we can use perceptual compression otherwise we can not
        if (m_Descriptor.m_bSRGB )
            Params.m_flags |= crn_comp_flags::cCRNCompFlagPerceptual;
        else
            Params.m_flags &= ~crn_comp_flags::cCRNCompFlagPerceptual;

        if( m_Descriptor.m_UsageType == xtexture_rsc::usage_type::INTENSITY ) 
            Params.m_flags |= crn_comp_flags::cCRNCompFlagGrayscaleSampling;
        else 
            Params.m_flags &= ~crn_comp_flags::cCRNCompFlagGrayscaleSampling;

        if ( m_Descriptor.hasAlpha() 
          && m_Descriptor.m_Compression == xtexture_rsc::compression_format::RGBA_BC1_A1 )
            Params.m_flags |= cCRNCompFlagDXT1AForTransparency;

             if (m_DebugType == debug_type::D0) Params.m_flags &= ~crn_comp_flags::cCRNCompFlagDebugging;
        else if (m_DebugType == debug_type::D1) Params.m_flags |= crn_comp_flags::cCRNCompFlagDebugging;
        else if (m_DebugType == debug_type::Dz) Params.m_flags |= crn_comp_flags::cCRNCompFlagDebugging;
        else Params.m_flags &= ~crn_comp_flags::cCRNCompFlagDebugging;

        // Check to make sure everything is OK
        if( Params.check() == false )
            throw(std::runtime_error("Parameters for the compressor (crunch) failed."));


        crn_uint32        CompressSize;
        crn_mipmap_params Mipmaps;
        Mipmaps.clear();

        // Set gamma filtering... 
        Mipmaps.m_gamma_filtering = m_Descriptor.m_bSRGB;

        //
        // Actual compression
        //
        {
            crn_uint32  Actual_quality_level;   // Print stats
            float       Actual_bitrate;

            Params.m_pProgress_func_data = this;
            Params.m_pProgress_func      = [](crn_uint32 phase_index, crn_uint32 total_phases, crn_uint32 subphase_index, crn_uint32 total_subphases, void* pUser_data_ptr) -> crn_bool
            {
                auto pThis = reinterpret_cast<implementation*>(pUser_data_ptr);
                auto i     = phase_index * total_subphases + subphase_index ;

                if ((i % 20) == 0 || (phase_index == (total_phases-1) && subphase_index == (total_subphases-1)))
                {
                    float total = static_cast<float>(total_phases * total_subphases);
                    pThis->displayProgressBar("Compression", i/total);
                }

                return true;
            };

            m_pDDSData = crn_compress
            ( Params
            , Mipmaps
            , CompressSize
            , &Actual_quality_level
            , &Actual_bitrate
            );

            if(m_pDDSData == nullptr )
                throw(std::runtime_error("The compressor (crunch) failed."));
        }

        //
        // Debug save the dds file
        //
        if (m_DebugType == debug_type::D1 || m_DebugType == debug_type::D1)
        {
            auto filename = std::format(L"{}\\FinalImage.dds", m_ResourceLogPath);

            // IF it suposed to have gamma make sure to convert it to sRGB
            FILE*   fp = nullptr;
            
            if (auto Err = _wfopen_s(&fp, filename.c_str(), L"wb"); Err != 0 || fp == nullptr )
            {
                std::array<wchar_t, 256> errMsg;
                if (_wcserror_s(errMsg.data(), errMsg.size(), Err) == 0)
                {
                    xerr::LogMessage<state::FAILURE>(std::format("Unable to save the dds: {}, {}", Err, xstrtool::To(errMsg.data())));
                }
                else
                {
                    xerr::LogMessage<state::FAILURE>(std::format("Unable to save the dds, system unkown error: {}", Err));
                }

                throw(std::runtime_error("Unable to save the dds..."));
            }

            // in the DDS file offset to dxgiFormat part of the DX10 header
            if (-1 == fseek(fp, 128, SEEK_SET))
                throw(std::runtime_error("Unable to save the Debug dds..."));

            if (1 != fwrite(m_pDDSData, CompressSize, 1, fp))
                throw(std::runtime_error("Unable to save the Debug dds..."));

            fclose(fp);
        }


        //
        // Convert from DDS format to xbitmap
        //
        if (auto Err = xbmp::tools::loader::LoadDSS(m_FinalBitmap, { reinterpret_cast<std::byte*>(m_pDDSData), CompressSize }); Err)
            throw(std::runtime_error(std::format("{}",Err.getMessage())) );
    }


    // https://stackoverflow.com/questions/76799117/how-to-convert-a-float-to-a-half-type-and-the-other-way-around-in-c
#include "immintrin.h"

    uint32_t float_as_uint32(float a)
    {
        uint32_t r;
        memcpy(&r, &a, sizeof r);
        return r;
    }

    uint16_t float2half_rn(float a)
    {
        uint32_t ia = float_as_uint32(a);
        uint16_t ir;

        ir = (ia >> 16) & 0x8000;
        if ((ia & 0x7f800000) == 0x7f800000) {
            if ((ia & 0x7fffffff) == 0x7f800000) {
                ir |= 0x7c00; /* infinity */
            }
            else {
                ir |= 0x7e00 | ((ia >> (24 - 11)) & 0x1ff); /* NaN, quietened */
            }
        }
        else if ((ia & 0x7f800000) >= 0x33000000) {
            int shift = (int)((ia >> 23) & 0xff) - 127;
            if (shift > 15) {
                ir |= 0x7c00; /* infinity */
            }
            else {
                ia = (ia & 0x007fffff) | 0x00800000; /* extract mantissa */
                if (shift < -14) { /* denormal */
                    ir |= ia >> (-1 - shift);
                    ia = ia << (32 - (-1 - shift));
                }
                else { /* normal */
                    ir |= ia >> (24 - 11);
                    ia = ia << (32 - (24 - 11));
                    ir = ir + ((14 + shift) << 10);
                }
                /* IEEE-754 round to nearest of even */
                if ((ia > 0x80000000) || ((ia == 0x80000000) && (ir & 1))) {
                    ir++;
                }
            }
        }
        return ir;
    }

    uint16_t float2half_rn_ref(float a)
    {
        __m128 pa = _mm_set_ps1(a);
        __m128i r16 = _mm_cvtps_ph(pa, _MM_FROUND_TO_NEAREST_INT);
        uint16_t res;
        memcpy(&res, &r16, sizeof res);
        return res;
    }

    float uint32_as_float(uint32_t a)
    {
        float r;
        memcpy(&r, &a, sizeof r);
        return r;
    }

    // Function to convert a float to an unsigned half-precision float (UF16)
    // UF16(unsigned float), 5 exponent bits + 11 mantissa bits
    uint16_t floatToUF16(float value)
    {
        // Interpret the float as an unsigned 32-bit integer
        uint32_t floatBits;
        std::memcpy(&floatBits, &value, sizeof(float));

        // Extract the sign, exponent, and mantissa from the float
        uint32_t sign     = (floatBits >> 31) & 0x1;
        uint32_t exponent = (floatBits >> 23) & 0xFF;
        uint32_t mantissa = floatBits & 0x7FFFFF;

        // Adjust the exponent from float to UF16
        int32_t newExponent = static_cast<int32_t>(exponent) - 127 + 15;

        // Handle special cases
        if (exponent == 0xFF) // NaN or Infinity
        {
            newExponent = 0x1F;
            if (mantissa != 0) // NaN
            {
                mantissa = 0x3FF;
            }
            else // Infinity
            {
                mantissa = 0;
            }
        }
        else if (newExponent <= 0) // Underflow to zero or denormalized number
        {
            if (newExponent < -10)
            {
                newExponent = 0;
                mantissa = 0;
            }
            else
            {
                mantissa = (mantissa | 0x800000) >> (1 - newExponent);
                newExponent = 0;
            }
        }
        else if (newExponent >= 0x1F) // Overflow to infinity
        {
            newExponent = 0x1F;
            mantissa = 0;
        }
        else // Normalized number
        {
            mantissa >>= 12;
        }

        // Combine the sign, exponent, and mantissa into the UF16 format
        uint16_t uf16 = ((newExponent&31) << 11) | (mantissa & 0x7FF);

        return uf16;
    }

    // UF16(unsigned float), 1 signed bit + 5 exponent bits + 10 mantissa bits
    uint16_t floatToSF16(float value)
    {
        // Interpret the float as an unsigned 32-bit integer
        uint32_t floatBits;
        std::memcpy(&floatBits, &value, sizeof(float));

        // Extract the sign, exponent, and mantissa from the float
        uint32_t sign = (floatBits >> 31) & 0x1;
        uint32_t exponent = (floatBits >> 23) & 0xFF;
        uint32_t mantissa = floatBits & 0x7FFFFF;

        // Adjust the exponent from float to SF16
        int32_t newExponent = static_cast<int32_t>(exponent) - 127 + 15;

        // Handle special cases
        if (exponent == 0xFF) // NaN or Infinity
        {
            newExponent = 0x1F;
            if (mantissa != 0) // NaN
            {
                mantissa = 0x3FF;
            }
            else // Infinity
            {
                mantissa = 0;
            }
        }
        else if (newExponent <= 0) // Underflow to zero or denormalized number
        {
            if (newExponent < -10)
            {
                newExponent = 0;
                mantissa = 0;
            }
            else
            {
                mantissa = (mantissa | 0x800000) >> (1 - newExponent);
                newExponent = 0;
            }
        }
        else if (newExponent >= 0x1F) // Overflow to infinity
        {
            newExponent = 0x1F;
            mantissa = 0;
        }
        else // Normalized number
        {
            mantissa >>= 13;
        }

        // Combine the sign, exponent, and mantissa into the SF16 format
        uint16_t sf16 = (sign << 15) | (newExponent << 10) | (mantissa & 0x3FF);

        return sf16;
    }

    //---------------------------------------------------------------------------------------------

    void UseCompressonatorHDRFriendlyFormat()
    {
        // If we are not dealing with HDR formats then we can skip this step
        if (m_Descriptor.m_UsageType != xtexture_rsc::usage_type::HDR_COLOR) return;

        xbitmap HDRHalfBitmap;

        auto FullColorDataSize = m_Bitmaps[0].getDataSize();
        auto HalfColorDataSize = (FullColorDataSize - sizeof(int))/2 + sizeof(int);
        auto FaceSize          = m_Bitmaps[0].getFaceSize()/2;
        auto pData             = new std::byte[HalfColorDataSize];

        pData[0] = pData[1] = pData[2] = pData[3] = std::byte{ 0u };

        HDRHalfBitmap.setup
        ( m_Bitmaps[0].getWidth()
        , m_Bitmaps[0].getHeight()
        , xbitmap::format::R16G16B16A16_SFLOAT
        , FaceSize
        , { pData, HalfColorDataSize }
        , true
        , 1
        , m_Bitmaps[0].getFrameCount()
        , m_Bitmaps[0].isCubemap()
        );

        struct half_color
        {
            std::uint16_t m_R;
            std::uint16_t m_G;
            std::uint16_t m_B;
            std::uint16_t m_A;
        };

        for( auto iFrame = 0, FrameCount = HDRHalfBitmap.getFrameCount(); iFrame < FrameCount; ++iFrame)
        {
            for (auto iFace = 0, FaceCount = HDRHalfBitmap.getFaceCount(); iFace < FaceCount; ++iFace)
            {
                const auto SrcFullColor  = m_Bitmaps[0].getMip<xcolorf>(0, iFace, iFrame);
                      auto DestHalfColor = HDRHalfBitmap.getMip<half_color>(0, iFace, iFrame);
                for ( auto i=0u; i< SrcFullColor.size(); ++i )
                {
                    auto& D = DestHalfColor[i];
                    auto& S = SrcFullColor[i];

                    D.m_R = half(S.m_R).bits();
                    D.m_G = half(S.m_G).bits();
                    D.m_B = half(S.m_B).bits();
                    D.m_A = half(S.m_A).bits();
                }
            }
        }

        // Set the final bitmap
        HDRHalfBitmap.setUWrapMode( m_Bitmaps[0].getUWrapMode() );
        HDRHalfBitmap.setVWrapMode( m_Bitmaps[0].getVWrapMode() );
        m_Bitmaps[0] = std::move(HDRHalfBitmap);
    }

    //---------------------------------------------------------------------------------------------

    // Super compression BASIS_UASTC applies: the descriptor asks for it, the texture may have it, and UASTC transcodes into its format
    bool UASTCTarget(void) const noexcept
    {
        using cf = xtexture_rsc::compression_format;
        const auto C = m_Descriptor.m_Compression;
        return m_Descriptor.m_SuperCompression == xtexture_rsc::super_compression::BASIS_UASTC && m_Descriptor.canSuperCompress()
            && (C == cf::RGBA_BC3_A8 || C == cf::RG_BC5 || C == cf::RGBA_BC7);       // (16-byte blocks: against BC1/BC4 UASTC files grow)
    }

    // Every mip of MipSet (8-bit RGBA, MipSet's table order) as UASTC blocks into m_UASTC: each 4x4 block encoded (a mip smaller than a
    // block repeats its edge pixels), then RDO over the mip's blocks when the strength is above 0 - blocks made more alike so zstd
    // (the file's xserializer packs) shares more of them, each kept within an error bound. Formats without alpha get an opaque alpha
    // (UASTC spends no bits on it).
    void EncodeUASTC(const CMP_MipSet& MipSet)
    {
        static std::once_flag s_Init;
        std::call_once(s_Init, [] { basisu::basisu_encoder_init(); });
        using cf = xtexture_rsc::compression_format;
        const bool  bAlpha  = m_Descriptor.m_Compression == cf::RGBA_BC3_A8 || m_Descriptor.m_Compression == cf::RGBA_BC7;
        // (0: no RDO; quadratic, the size falls fastest at the low end - a 4K BC7: 0.5 -> 65% of plain, 1 -> 62%; basisu's default lambda 0.5)
        const float Lambda  = 3.0f * m_Descriptor.m_SuperCompressionStrength * m_Descriptor.m_SuperCompressionStrength;
        const int   nLevels = MipSet.m_nMipLevels * MipSet.m_nDepth;
        const int   nThreads = std::max(1, getThreadCount());
        basisu::job_pool Pool(nThreads);
        m_UASTC.assign(nLevels, {});
        for (int i = 0; i < nLevels; ++i)
        {
            const auto&    L   = *MipSet.m_pMipLevelTable[i];
            const int      W   = L.m_nWidth, H = L.m_nHeight, BW = (W + 3) / 4, BH = (H + 3) / 4;
            const auto*    pPx = reinterpret_cast<const std::uint8_t*>(L.m_pbData);
            std::vector<basist::uastc_block> Blocks(std::size_t(BW) * BH);
            std::vector<basisu::color_rgba>  Pixels(std::size_t(BW) * BH * 16);
            #pragma omp parallel for schedule(dynamic)
            for (int by = 0; by < BH; ++by)
                for (int bx = 0; bx < BW; ++bx)
                {
                    basisu::color_rgba* pB = &Pixels[(std::size_t(by) * BW + bx) * 16];
                    for (int y = 0; y < 4; ++y)
                        for (int x = 0; x < 4; ++x)
                        {
                            const int      sx = std::min(bx * 4 + x, W - 1), sy = std::min(by * 4 + y, H - 1);
                            const auto*    p  = pPx + (std::size_t(sy) * W + sx) * 4;
                            pB[y * 4 + x].set(p[0], p[1], p[2], bAlpha ? p[3] : 255);
                        }
                    basisu::encode_uastc(reinterpret_cast<const std::uint8_t*>(pB), Blocks[std::size_t(by) * BW + bx], basisu::cPackUASTCLevelDefault);
                }
            if (Lambda > 0)
            {
                basisu::uastc_rdo_params Params;
                Params.m_lambda = Lambda;
                basisu::uastc_rdo(static_cast<std::uint32_t>(Blocks.size()), Blocks.data(), Pixels.data(), Params, basisu::cPackUASTCLevelDefault, &Pool, nThreads);
            }
            m_UASTC[i].resize(Blocks.size() * sizeof(basist::uastc_block));
            std::memcpy(m_UASTC[i].data(), Blocks.data(), m_UASTC[i].size());
        }
    }

    // Super compression BASIS_ETC1S applies: asked for, the texture may have it (a cube map too: its faces share the codebooks), a format ETC1S transcodes into
    bool ETC1STarget(void) const noexcept
    {
        using cf = xtexture_rsc::compression_format;
        const auto C = m_Descriptor.m_Compression;
        return m_Descriptor.m_SuperCompression == xtexture_rsc::super_compression::BASIS_ETC1S && m_Descriptor.canSuperCompress()
            && (C == cf::RGB_BC1 || C == cf::RGBA_BC3_A8 || C == cf::R_BC4 || C == cf::RG_BC5 || C == cf::RGBA_BC7);
    }

    // Our mips (MipSet, 8-bit RGBA, every face an image of its own) through Basis's ETC1S encoder (its frontend builds the codebooks shared
    // by every mip and face), then its .basis file split: the codebooks and Huffman tables ([counts and sizes][endpoints][selectors][tables],
    // xtexture_basis::etc1s) and each (mip, face)'s slices ([colour bytes u32][alpha bytes u32][colour slice][alpha slice]) into m_UASTC -
    // face 0's smallest mip led by the codebooks ([u32 size][...]), so they are with the tail; a mip's faces padded to one size. Channels as Basis's formats read them: BC4 its red in the colour slice, BC5 red there and green in the alpha
    // slice, BC3/BC7 an alpha slice. Strength 0 -> quality 255, 1 -> quality 1 (smaller codebooks).
    void EncodeETC1S(const CMP_MipSet& MipSet)
    {
        static std::once_flag s_Init;
        std::call_once(s_Init, [] { basisu::basisu_encoder_init(); });
        using cf = xtexture_rsc::compression_format;
        const auto C = m_Descriptor.m_Compression;
        basisu::basis_compressor_params P;
        const int nMips = MipSet.m_nMipLevels, nFaces = std::max(1, static_cast<int>(MipSet.m_nDepth));     // (a cube map: its 6 faces are 6 images of one basis file - one set of codebooks for all)
        P.m_source_mipmap_images.resize(nFaces);
        for (int i = 0; i < nMips; ++i)
            for (int f = 0; f < nFaces; ++f)
            {
                const auto& L = *MipSet.m_pMipLevelTable[i * nFaces + f];
                basisu::image Img(L.m_nWidth, L.m_nHeight);
                const auto* pPx = reinterpret_cast<const std::uint8_t*>(L.m_pbData);
                for (int y = 0; y < L.m_nHeight; ++y) for (int x = 0; x < L.m_nWidth; ++x) { const auto* q = pPx + (std::size_t(y) * L.m_nWidth + x) * 4; Img(x, y).set(q[0], q[1], q[2], q[3]); }
                if (i == 0) P.m_source_images.push_back(Img);
                else        P.m_source_mipmap_images[f].push_back(Img);
            }
        P.m_quality_level   = std::clamp(static_cast<int>(std::lround(255.0f - 254.0f * m_Descriptor.m_SuperCompressionStrength)), 1, 255);
        P.m_perceptual      = m_Descriptor.m_bSRGB;
        P.m_check_for_alpha = false;
        P.m_force_alpha     = C == cf::RGBA_BC3_A8 || C == cf::RGBA_BC7 || C == cf::RG_BC5;
        if (C == cf::R_BC4) { P.m_swizzle[0] = P.m_swizzle[1] = P.m_swizzle[2] = 0; P.m_swizzle[3] = 3; }
        if (C == cf::RG_BC5) { P.m_swizzle[0] = P.m_swizzle[1] = P.m_swizzle[2] = 0; P.m_swizzle[3] = 1; }
        P.m_status_output   = false;
        P.m_multithreading  = true;
        basisu::job_pool Pool(std::max(1, getThreadCount()));
        P.m_pJob_pool       = &Pool;
        basisu::basis_compressor Comp;
        if (!Comp.init(P) || Comp.process() != basisu::basis_compressor::cECSuccess) throw std::runtime_error("Basis ETC1S encoding failed");

        const auto& F = Comp.get_output_basis_file();
        const auto& H = *reinterpret_cast<const basist::basis_file_header*>(F.data());
        const auto* pSlices = reinterpret_cast<const basist::basis_slice_desc*>(F.data() + static_cast<std::uint32_t>(H.m_slice_desc_file_ofs));
        const auto  Bytes = [&](std::uint32_t Ofs, std::uint32_t Size) { return std::span<const std::byte>{ reinterpret_cast<const std::byte*>(F.data()) + Ofs, Size }; };
        std::vector<std::byte> Codebooks(20);
        const std::uint32_t Head[5] = { static_cast<std::uint32_t>(H.m_total_endpoints), static_cast<std::uint32_t>(H.m_endpoint_cb_file_size)
                                      , static_cast<std::uint32_t>(H.m_total_selectors), static_cast<std::uint32_t>(H.m_selector_cb_file_size), static_cast<std::uint32_t>(H.m_tables_file_size) };
        std::memcpy(Codebooks.data(), Head, sizeof(Head));
        for (const auto B : { Bytes(H.m_endpoint_cb_file_ofs, H.m_endpoint_cb_file_size), Bytes(H.m_selector_cb_file_ofs, H.m_selector_cb_file_size), Bytes(H.m_tables_file_ofs, H.m_tables_file_size) })
            Codebooks.insert(Codebooks.end(), B.begin(), B.end());

        // each (face, mip) piece (MipSet's order: mip * faces + face): [colour slice bytes u32][alpha slice bytes u32][colour slice][alpha slice]
        std::vector<std::vector<std::byte>> Colour(std::size_t(nMips) * nFaces), Alpha(Colour.size());
        for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(H.m_total_slices); ++i)
        {
            const auto& S    = pSlices[i];
            const auto  Data = Bytes(S.m_file_ofs, S.m_file_size);
            auto&       V    = ((static_cast<std::uint32_t>(S.m_flags) & basist::cSliceDescFlagsHasAlpha) == 0 ? Colour : Alpha)[std::size_t(S.m_level_index) * nFaces + S.m_image_index];
            V.assign(Data.begin(), Data.end());
        }
        m_UASTC.assign(Colour.size(), {});
        for (std::size_t i = 0; i < m_UASTC.size(); ++i)
        {
            const std::uint32_t Sizes[2] = { static_cast<std::uint32_t>(Colour[i].size()), static_cast<std::uint32_t>(Alpha[i].size()) };
            m_UASTC[i].resize(sizeof(Sizes)); std::memcpy(m_UASTC[i].data(), Sizes, sizeof(Sizes));
            m_UASTC[i].insert(m_UASTC[i].end(), Colour[i].begin(), Colour[i].end());
            m_UASTC[i].insert(m_UASTC[i].end(), Alpha[i].begin(), Alpha[i].end());
        }
        // the codebooks lead face 0's smallest mip ([u32 size][codebooks]): the tail is always read, so every load has them
        {
            std::vector<std::byte> Lead(4);
            const std::uint32_t n = static_cast<std::uint32_t>(Codebooks.size()); std::memcpy(Lead.data(), &n, 4);
            Lead.insert(Lead.end(), Codebooks.begin(), Codebooks.end());
            auto& First = m_UASTC[std::size_t(nMips - 1) * nFaces];
            First.insert(First.begin(), Lead.begin(), Lead.end());
        }
        // the file has one size per mip for all its faces (the xbitmap layout: one offset per mip) and the faces' slices differ: padded to the biggest
        // (zeros: zstd makes them nothing; the slice sizes in front say where the data ends)
        for (int m = 0; m < nMips; ++m)
        {
            std::size_t Max = 0;
            for (int f = 0; f < nFaces; ++f) Max = std::max(Max, m_UASTC[std::size_t(m) * nFaces + f].size());
            for (int f = 0; f < nFaces; ++f) m_UASTC[std::size_t(m) * nFaces + f].resize(Max);
        }
    }

    // Super compression BASIS_UASTC_HDR applies: asked for, unsigned BC6H (UASTC HDR 4x4 transcodes into that only)
    bool UASTCHDRTarget(void) const noexcept
    {
        return m_Descriptor.m_SuperCompression == xtexture_rsc::super_compression::BASIS_UASTC_HDR && m_Descriptor.canSuperCompress()
            && m_Descriptor.m_UsageType == xtexture_rsc::usage_type::HDR_COLOR && m_Descriptor.m_Compression == xtexture_rsc::compression_format::RGB_UHDR_BC6;
    }

    // Every mip of MipSet (half float RGBA, MipSet's table order) as UASTC HDR 4x4 blocks (ASTC HDR, 16 bytes) into m_UASTC: each 4x4 block (a mip
    // smaller than a block repeats its edge pixels) goes through Basis's encoder, which makes the candidates that also transcode to BC6H and
    // we keep the one with the least combined error (as basis_compressor does, its default weight .65 for the BC6H error). Texels are made
    // finite and non-negative and clamped to what an ASTC HDR block holds. The strength is the encoder's effort: 0 -> level 4 (slowest, most
    // modes tried), 1 -> level 0 (fastest, one mode) - the HDR 4x4 encoder has no rate-distortion optimisation to turn up.
    void EncodeUASTCHDR(const CMP_MipSet& MipSet)
    {
        static std::once_flag s_Init;
        std::call_once(s_Init, [] { basisu::basisu_encoder_init(); });
        basisu::uastc_hdr_4x4_codec_options Options;
        Options.set_quality_level(basisu::uastc_hdr_4x4_codec_options::cMaxLevel - static_cast<int>(std::lround(basisu::uastc_hdr_4x4_codec_options::cMaxLevel * m_Descriptor.m_SuperCompressionStrength)));
        Options.m_r_err_scale = Options.m_g_err_scale = 1.0f;
        Options.m_bc6h_err_weight = 0.65f;
        const int nLevels = MipSet.m_nMipLevels * MipSet.m_nDepth;
        m_UASTC.assign(nLevels, {});
        for (int i = 0; i < nLevels; ++i)
        {
            const auto& L  = *MipSet.m_pMipLevelTable[i];
            const int   W  = L.m_nWidth, H = L.m_nHeight, BW = (W + 3) / 4, BH = (H + 3) / 4;
            const auto* pPx = reinterpret_cast<const std::uint16_t*>(L.m_pbData);
            m_UASTC[i].resize(std::size_t(BW) * BH * sizeof(basist::astc_blk));
            auto*       pOut = reinterpret_cast<basist::astc_blk*>(m_UASTC[i].data());
            std::atomic<bool> bFail{ false };
            #pragma omp parallel
            {
                basisu::vector<basisu::astc_hdr_4x4_pack_results> Results;
                #pragma omp for schedule(dynamic)
                for (int by = 0; by < BH; ++by)
                    for (int bx = 0; bx < BW; ++bx)
                    {
                        float                 Rgb[16 * 3];
                        basist::half_float    Half[16 * 3];
                        for (int y = 0; y < 4; ++y)
                            for (int x = 0; x < 4; ++x)
                                for (int c = 0; c < 3; ++c)
                                {
                                    const int   sx = std::min(bx * 4 + x, W - 1), sy = std::min(by * 4 + y, H - 1);
                                    float       v  = basist::half_to_float(pPx[(std::size_t(sy) * W + sx) * 4 + c]);
                                    if (!(v > 0.0f)) v = 0.0f;                                          // (negative, NaN, -0)
                                    v = std::min(v, basist::ASTC_HDR_MAX_VAL);                          // (and Inf)
                                    Rgb[(y * 4 + x) * 3 + c]  = v;
                                    Half[(y * 4 + x) * 3 + c] = basisu::float_to_half_non_neg_no_nan_inf(v);
                                }
                        if (!basisu::astc_hdr_4x4_enc_block(Rgb, Half, Options, Results)) { bFail = true; continue; }
                        double BestErr = 1e+30; int Best = 0;
                        for (int k = 0; k < static_cast<int>(Results.size()); ++k)
                        {
                            basist::half_float Unpacked[16 * 3];
                            basisu::unpack_bc6h(&Results[k].m_bc6h_block, Unpacked, false);
                            const double Err = basisu::compute_block_error(16, Half, Unpacked, Options) * Options.m_bc6h_err_weight + Results[k].m_best_block_error * (1.0 - Options.m_bc6h_err_weight);
                            if (k == 0 || Err < BestErr) { BestErr = Err; Best = k; }
                        }
                        basisu::astc_hdr_4x4_pack_results_to_block(pOut[std::size_t(by) * BW + bx], Results[Best]);
                    }
            }
            if (bFail) throw std::runtime_error("Basis UASTC HDR encoding failed");
        }
    }

    void UseCompressonator(void)
    {
        constexpr static auto TextureConversionTable = []() consteval ->auto
        {
            std::array< CMP_FORMAT, static_cast<std::int32_t>(xtexture_rsc::compression_format::count_v) > Array = { CMP_FORMAT::CMP_FORMAT_Unknown };

            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RGB_BC1)]             = CMP_FORMAT::CMP_FORMAT_BC1;
            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RGBA_BC1_A1)]         = CMP_FORMAT::CMP_FORMAT_BC1;
            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RGBA_BC3_A8)]         = CMP_FORMAT::CMP_FORMAT_BC3;
            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::R_BC4)]               = CMP_FORMAT::CMP_FORMAT_BC4;
            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RG_BC5)]              = CMP_FORMAT::CMP_FORMAT_BC5;
            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RGB_UHDR_BC6)]        = CMP_FORMAT::CMP_FORMAT_BC6H;
            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RGB_SHDR_BC6)]        = CMP_FORMAT::CMP_FORMAT_BC6H_SF;
            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RGBA_BC7)]            = CMP_FORMAT::CMP_FORMAT_BC7;
            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RGB_SUPER_COMPRESS)]  = CMP_FORMAT::CMP_FORMAT_BASIS;
            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RGBA_SUPER_COMPRESS)] = CMP_FORMAT::CMP_FORMAT_BASIS;
            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RGBA_UNCOMPRESSED)]   = CMP_FORMAT::CMP_FORMAT_RGBA_8888;
            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::R_UNCOMPRESSED)]      = CMP_FORMAT::CMP_FORMAT_R_8;

            return Array;
        }();

        constexpr static auto ChannelConversionTable = []() consteval ->auto
        {
            std::array< CMP_BYTE, static_cast<std::int32_t>(xtexture_rsc::compression_format::count_v) > Array = { 0 };

            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::R_UNCOMPRESSED)]      = 1;
            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RGB_BC1)]             = 3;
            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RGBA_BC1_A1)]         = 4;
            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RGBA_BC3_A8)]         = 4;
            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::R_BC4)]               = 1;
            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RG_BC5)]              = 2;
            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RGB_UHDR_BC6)]        = 4;
            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RGB_SHDR_BC6)]        = 4;
            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RGBA_BC7)]            = 4;
            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RGB_SUPER_COMPRESS)]  = 3;
            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RGBA_SUPER_COMPRESS)] = 4;
            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RGBA_UNCOMPRESSED)]   = 4;

            return Array;
        }();

        constexpr static auto DataTypeConversionTable = []() consteval ->auto
        {
            std::array< CMP_TextureDataType, static_cast<std::int32_t>(xtexture_rsc::compression_format::count_v) > Array = { CMP_TextureDataType::TDT_ARGB };

            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::R_UNCOMPRESSED)]      = CMP_TextureDataType::TDT_XRGB;
            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RGB_BC1)]             = CMP_TextureDataType::TDT_XRGB;
            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RGBA_BC1_A1)]         = CMP_TextureDataType::TDT_ARGB;
            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RGBA_BC3_A8)]         = CMP_TextureDataType::TDT_ARGB;
            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::R_BC4)]               = CMP_TextureDataType::TDT_XRGB;
            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RG_BC5)]              = CMP_TextureDataType::TDT_XRGB;
            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RGB_UHDR_BC6)]        = CMP_TextureDataType::TDT_XRGB;
            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RGB_SHDR_BC6)]        = CMP_TextureDataType::TDT_XRGB;
            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RGBA_BC7)]            = CMP_TextureDataType::TDT_XRGB;
            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RGB_SUPER_COMPRESS)]  = CMP_TextureDataType::TDT_XRGB;
            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RGBA_SUPER_COMPRESS)] = CMP_TextureDataType::TDT_ARGB;
            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RGBA_UNCOMPRESSED)]   = CMP_TextureDataType::TDT_ARGB;

            return Array;
        }();

        //
        // Initialize the framework
        // 
        CMP_InitFramework();

        //
        // Setup the mip tables
        //
        constexpr auto max_mip_levels_v = 20 * 6;
        CMP_MipLevel** MipLevelTable = new CMP_MipLevel*[max_mip_levels_v] {};
        for (int i = 0; i < max_mip_levels_v; ++i) MipLevelTable[i] = new CMP_MipLevel();

        //
        // Set up our texture 
        //
        CMP_MipSet MipSet;
        memset(&MipSet, 0, sizeof(CMP_MipSet));

        MipSet.m_nWidth             = static_cast<CMP_INT>(m_Bitmaps[0].getWidth());
        MipSet.m_nHeight            = static_cast<CMP_INT>(m_Bitmaps[0].getHeight());
        MipSet.m_nDepth             = m_Bitmaps[0].isCubemap() ? 6 : 1;
        MipSet.m_format             = m_Descriptor.m_UsageType == xtexture_rsc::usage_type::HDR_COLOR ? CMP_FORMAT::CMP_FORMAT_RGBA_16F : CMP_FORMAT::CMP_FORMAT_ARGB_8888;
        MipSet.m_ChannelFormat      = m_Descriptor.m_UsageType == xtexture_rsc::usage_type::HDR_COLOR ? CF_Float16 : CF_8bit;
        MipSet.m_TextureDataType    = m_Descriptor.m_UsageType == xtexture_rsc::usage_type::TANGENT_NORMAL ? TextureDataType::TDT_NORMAL_MAP : DataTypeConversionTable[static_cast<std::int32_t>(m_Descriptor.m_Compression)];
        MipSet.m_TextureType        = m_Bitmaps[0].isCubemap() ? TT_CubeMap : TT_2D;
        MipSet.m_Flags              = 0;
        MipSet.m_CubeFaceMask       = m_Bitmaps[0].isCubemap() ? 0x3f : 0; // MS_CF_All
        MipSet.m_dwFourCC           = 0;
        MipSet.m_dwFourCC2          = 0;
        MipSet.m_nMaxMipLevels      = m_Bitmaps[0].isCubemap() ? static_cast<CMP_INT>(max_mip_levels_v/6) : static_cast<CMP_INT>(max_mip_levels_v);
        MipSet.m_nMipLevels         = 1;
        MipSet.m_transcodeFormat    = CMP_FORMAT::CMP_FORMAT_Unknown;
        MipSet.m_compressed         = false;
        MipSet.m_isDeCompressed     = CMP_FORMAT::CMP_FORMAT_Unknown;
        MipSet.m_swizzle            = false;
        MipSet.m_nBlockWidth        = 0;
        MipSet.m_nBlockHeight       = 0;
        MipSet.m_nBlockDepth        = 0;
        MipSet.m_isSigned           = m_Descriptor.m_Compression == xtexture_rsc::compression_format::RGB_SHDR_BC6 ? true : false;
        MipSet.m_nChannels          = ChannelConversionTable[static_cast<std::int32_t>(m_Descriptor.m_Compression)];
        MipSet.dwWidth              = MipSet.m_nWidth;
        MipSet.dwHeight             = MipSet.m_nHeight;
        MipSet.dwDataSize           = static_cast<CMP_DWORD>(m_Bitmaps[0].getFaceSize());
        MipSet.pData                = new CMP_BYTE[MipSet.dwDataSize];

        //
        // If we do HDR let us convert to f16 as Compressonator can not handle f32
        //
        memcpy(MipSet.pData, reinterpret_cast<CMP_BYTE*>(m_Bitmaps[0].getMip<std::byte>(0).data()), MipSet.dwDataSize);

        const auto tMips = std::chrono::steady_clock::now();
        if (true)
        {
            xbmp::tools::mips::mips_filter_type FilterType;
            bool                                bCubeMapBRDF = false;

            switch( m_Descriptor.m_MipmapFilter )
            {
            case xtexture_rsc::mipmap_filter::BOX:          FilterType = xbmp::tools::mips::mips_filter_type::BOX; break;
            case xtexture_rsc::mipmap_filter::TRIANGLE:     FilterType = xbmp::tools::mips::mips_filter_type::TRIANGLE; break;
            case xtexture_rsc::mipmap_filter::KAISER:       FilterType = xbmp::tools::mips::mips_filter_type::KAISER; break;
            case xtexture_rsc::mipmap_filter::LANCZOS:      FilterType = xbmp::tools::mips::mips_filter_type::LANCZOS; break;
            case xtexture_rsc::mipmap_filter::CUBE_MAP_GGX_ROUGHNESS:
                if (m_Bitmaps[0].isCubemap() == false)
                {
                    LogMessage(msg_type::WARNING, "You selected CUBE_MAP_BRDF but you do not have a cube map, I will change the filter to KAISER");
                    FilterType = xbmp::tools::mips::mips_filter_type::KAISER;
                }
                else
                {
                    bCubeMapBRDF = true;
                }
            }

            // Cutouts keep their coverage at the Alpha Threshold across the mips (blended opacity is filtered as it is)
            const bool AlphaToCoverrage = m_Descriptor.isCutout();

            if (bCubeMapBRDF)
            {
                xbitmap Temp = std::move(m_Bitmaps[0]);

                // First generate all the mipmaps as it is required for the Prefilter map
                xbmp::tools::mips::GenerateMipMaps
                ( Temp
                , 1
                , m_Descriptor.m_UsageType == xtexture_rsc::usage_type::TANGENT_NORMAL
                , xbmp::tools::mips::mips_filter_type::KAISER
                , AlphaToCoverrage
                , m_Descriptor.m_AlphaThreshold/255.f
                );

                displayProgressBar( "CUBE_MAP_GGX_ROUGHNESS", 0);

                // OK now we can compute the final prefilter
                xbmp::tools::lighting::PrefilterCubemap
                ( Temp
                , m_Bitmaps[0]
                , [&](float P)
                {
                    displayProgressBar("CUBE_MAP_GGX_ROUGHNESS", P*0.9f);
                }
                , xbmp::tools::mips::ComputeMaxMips(m_Descriptor.m_MipCustomMinSize, Temp.getWidth(), Temp.getHeight() )
                );

                displayProgressBar("CUBE_MAP_GGX_ROUGHNESS", 1);
            }
            else
            {
                xbmp::tools::mips::GenerateMipMaps
                ( m_Bitmaps[0]
                , m_Descriptor.m_MipCustomMinSize
                , m_Descriptor.m_UsageType == xtexture_rsc::usage_type::TANGENT_NORMAL
                , FilterType
                , AlphaToCoverrage
                , m_Descriptor.m_AlphaThreshold/255.f
                );
            }

            PackNormalChannels(m_Bitmaps[0]);
            LogMessage(msg_type::INFO, std::format("Mips: {:.0f} ms", std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tMips).count()));

            int depth = m_Bitmaps[0].getFaceCount();
            int mip_levels = m_Bitmaps[0].getMipCount();
            MipSet.m_nMipLevels = mip_levels;
            MipSet.m_nMaxMipLevels = mip_levels; // Adjust
            CMP_MipLevel** table = new CMP_MipLevel * [mip_levels * depth];
            int index = 0;
            for (int level = 0; level < mip_levels; ++level) 
            {
                int lw = std::max(1, MipSet.m_nWidth >> level);
                int lh = std::max(1, MipSet.m_nHeight >> level);
                std::uint32_t lsize = lw * lh * (MipSet.m_ChannelFormat == CF_8bit ? 4 : (MipSet.m_ChannelFormat == CF_Float16 ? 8 : 16));
                for (int face = 0; face < depth; ++face) 
                {
                    table[index] = new CMP_MipLevel();
                    table[index]->m_nWidth = lw;
                    table[index]->m_nHeight = lh;
                    table[index]->m_dwLinearSize = lsize;
                    table[index]->m_pbData = new CMP_BYTE[lsize];
                    auto span = m_Bitmaps[0].getMip<std::byte>(level, face);
                    std::memcpy(table[index]->m_pbData, span.data(), lsize);
                    ++index;
                }
            }
            MipSet.m_pMipLevelTable = table;
            MipSet.pData = nullptr; // No single pData
            MipSet.dwDataSize = 0;
        }
        else
        {
            for( int i=1; i< MipSet.m_nDepth; ++i )
            {
                MipLevelTable[i]->m_nWidth          = MipSet.dwWidth;
                MipLevelTable[i]->m_nHeight         = MipSet.m_nHeight;
                MipLevelTable[i]->m_dwLinearSize    = MipSet.dwDataSize;
                MipLevelTable[i]->m_pbData          = new CMP_BYTE[MipSet.dwDataSize];
                memcpy(MipLevelTable[i]->m_pbData, reinterpret_cast<CMP_BYTE*>(m_Bitmaps[0].getMip<std::byte>(0, i).data()), MipSet.dwDataSize);
            }

            MipLevelTable[0]->m_nWidth       = MipSet.dwWidth;
            MipLevelTable[0]->m_nHeight      = MipSet.dwHeight;
            MipLevelTable[0]->m_dwLinearSize = MipSet.dwDataSize;
            MipLevelTable[0]->m_pbData       = MipSet.pData;

            MipSet.m_pMipLevelTable    = MipLevelTable;

            //
            // Generate the mipmaps
            //
            {
                CMP_CFilterParams   CFilterParam  = {};

                CFilterParam.dwMipFilterOptions = 0;
                CFilterParam.nFilterType        = 1;    // Using D3DX options (Seems like it requires the GPU to actually run the filters)

                CFilterParam.dwMipFilterOptions = CFilterParam.dwMipFilterOptions & 0xFFFFFFE0u | CMP_D3DX_FILTER_BOX;

                if (m_Descriptor.m_UWrap == xtexture_rsc::wrap_type::MIRROR || m_Descriptor.m_VWrap == xtexture_rsc::wrap_type::MIRROR ) 
                    CFilterParam.dwMipFilterOptions |= CMP_D3DX_FILTER_MIRROR;
                else
                    CFilterParam.dwMipFilterOptions &= ~CMP_D3DX_FILTER_MIRROR;

                // Does this do anything?
                if (m_Descriptor.m_bSRGB )
                    CFilterParam.dwMipFilterOptions |= CMP_D3DX_FILTER_SRGB;
                else
                    CFilterParam.dwMipFilterOptions &= ~CMP_D3DX_FILTER_SRGB;

                CFilterParam.nMinSize           = (m_Descriptor.m_bGenerateMips==false) ? std::max(MipSet.m_nHeight, MipSet.m_nWidth) : (m_Descriptor.m_MipCustomMinSize*2-1);//CMP_CalcMaxMipLevel(MipSet.m_nHeight, MipSet.m_nWidth, true));
                CFilterParam.fGammaCorrection   = 1.0f;

                // This line below does not seem to change anything... 
                CFilterParam.useSRGB            = m_Descriptor.m_bSRGB;

                CMP_GenerateMIPLevelsEx(&MipSet, &CFilterParam);
            }
        }

        // Super compression: the same mips as UASTC blocks (the file stores those; the GPU format's blocks below set its format and flags)
        if (UASTCTarget()) { EncodeUASTC(MipSet); m_StoredEncoding = xtexture_file::stored_encoding::UASTC; LogMessage(msg_type::INFO, std::format("Super Compression BASIS_UASTC, strength {:.2f}", m_Descriptor.m_SuperCompressionStrength)); }
        if (UASTCHDRTarget()) { EncodeUASTCHDR(MipSet); m_StoredEncoding = xtexture_file::stored_encoding::UASTC_HDR; LogMessage(msg_type::INFO, std::format("Super Compression BASIS_UASTC_HDR, strength {:.2f}", m_Descriptor.m_SuperCompressionStrength)); }
        if (ETC1STarget()) { EncodeETC1S(MipSet); m_StoredEncoding = xtexture_file::stored_encoding::ETC1S; LogMessage(msg_type::INFO, std::format("Super Compression BASIS_ETC1S, strength {:.2f}", m_Descriptor.m_SuperCompressionStrength)); }

        //
        // Set the compression type
        //
        CMP_MipSet MipSetCompressed;
        {
            KernelOptions KernelOps;

            float Scalar;
                 if (m_OptimizationType == xresource_pipeline::compiler::base::optimization_type::O0) Scalar = 0.0f;
            else if (m_OptimizationType == xresource_pipeline::compiler::base::optimization_type::O1) Scalar = m_Descriptor.m_Quality;
            else if (m_OptimizationType == xresource_pipeline::compiler::base::optimization_type::Oz) Scalar = 1.0f;
            else Scalar = m_Descriptor.m_Quality;

            memset(&KernelOps, 0, sizeof(KernelOps));
            KernelOps.format        = TextureConversionTable[static_cast<std::int32_t>(m_Descriptor.m_Compression)];
            KernelOps.fquality      = std::clamp(Scalar, 0.05f, 1.0f);
            KernelOps.threads       = std::min(getThreadCount(), 128);     // -THREADS (0 was Compressonator's own choice: ~2 per core in every compiler at once)
            KernelOps.getPerfStats  = true;

                 if (m_DebugType == debug_type::D0) KernelOps.getDeviceInfo = false;
            else if (m_DebugType == debug_type::D1) KernelOps.getDeviceInfo = true;
            else if (m_DebugType == debug_type::Dz) KernelOps.getDeviceInfo = true;

            // Set alpha compatibility for textures that need it
            if (m_Descriptor.m_Compression == xtexture_rsc::compression_format::RGBA_BC1_A1 
             && m_Descriptor.hasAlpha() )
            {
                KernelOps.bc15.useAlphaThreshold = true;
                KernelOps.bc15.alphaThreshold    = m_Descriptor.m_AlphaThreshold;
            }

            // I have not idea what this does...
            KernelOps.useSRGBFrames = m_Descriptor.m_bSRGB;

            //
            // handle gamma textures
            //
            if ( m_Descriptor.m_bSRGB )
            {
                // Set channel weights for better perceptual compression
                KernelOps.bc15.useChannelWeights = true;
                KernelOps.bc15.channelWeights[0] = 0.3086f; // Red
                KernelOps.bc15.channelWeights[1] = 0.6094f; // Green
                KernelOps.bc15.channelWeights[2] = 0.0820f; // Blue
            }

            //
            // Compress the texture
            //
            if(m_Descriptor.m_Compression == xtexture_rsc::compression_format::RGBA_UNCOMPRESSED)
            {
                MipSetCompressed = MipSet;
                memset(&MipSet, 0, sizeof(CMP_MipSet));
            }
            else if (m_Descriptor.m_Compression == xtexture_rsc::compression_format::R_UNCOMPRESSED)
            {
                // R_UNCOMPRESSED bypasses CMP_ProcessTexture too, same reasoning as RGBA_UNCOMPRESSED
                // just above - CMP_ProcessTexture is fundamentally a BLOCK-COMPRESSION entry point
                // (confirmed empirically: targeting CMP_FORMAT_R_8 through it fails outright with
                // "Unable to compress the texture", not a quality/quantization complaint - it simply
                // doesn't accept plain uncompressed conversions). So the R-channel extraction from the
                // source's 4-channel ARGB8888 data has to happen by hand here instead.
                //
                // By this point MipSet.pData/dwDataSize are ALREADY null/0 (zeroed a few dozen lines
                // above, right after the mip-level table was built) - every mip/face's real pixel data
                // lives in MipSet.m_pMipLevelTable[i]->m_pbData from here on, which is what
                // downstream code (DDS export, the xbitmap conversion below) actually reads. A shallow
                // `MipSetCompressed = MipSet` alone - which is all RGBA_UNCOMPRESSED needs, since
                // source and destination are identical there - would leave every level's own m_pbData
                // pointing at the stale 4-channel buffer under a claimed 1-channel format, so each
                // level has to be rebuilt individually instead.
                MipSetCompressed = MipSet;
                MipSetCompressed.m_format        = CMP_FORMAT::CMP_FORMAT_R_8;
                MipSetCompressed.m_nChannels     = 1;
                MipSetCompressed.m_TextureDataType = CMP_TextureDataType::TDT_XRGB;
                MipSetCompressed.m_compressed    = false;

                const int Depth     = m_Bitmaps[0].isCubemap() ? 6 : 1;
                const int LevelCount = MipSetCompressed.m_nMipLevels * Depth;
                for (int i = 0; i < LevelCount; ++i)
                {
                    auto*        pLevel   = MipSetCompressed.m_pMipLevelTable[i];
                    const auto*  pSrcRGBA = pLevel->m_pbData;
                    const std::uint32_t PixelCount = static_cast<std::uint32_t>(pLevel->m_nWidth) * static_cast<std::uint32_t>(pLevel->m_nHeight);
                    auto* pDstR = new CMP_BYTE[PixelCount];
                    for (std::uint32_t p = 0; p < PixelCount; ++p) pDstR[p] = pSrcRGBA[p * 4]; // R is channel 0, see LoadImageByCompressonator's own DecompressTexture (always ARGB_8888)
                    delete[] pLevel->m_pbData;
                    pLevel->m_pbData      = pDstR;
                    pLevel->m_dwLinearSize = PixelCount;
                }

                memset(&MipSet, 0, sizeof(CMP_MipSet)); // ownership of the (now R8) mip table moved to MipSetCompressed
            }
            else
            {
                static int   s_ActualProgress;
                static int   s_nMipMaps;
                static int   s_Updates;
                static base* s_pBase;
                static float s_total;

                s_nMipMaps       = MipSet.m_nMipLevels * (m_Bitmaps[0].isCubemap() ? 6 : 1);
                s_ActualProgress = 0;
                s_Updates        = 0;
                s_pBase          = this;
                s_total          = 0;
                memset(&MipSetCompressed, 0, sizeof(CMP_MipSet));

                // The GPU when there is one and it has the format's kernel; Compressonator on the CPU otherwise (the same result layout)
                if (EncodeOnGPU(MipSet, MipSetCompressed, KernelOps))
                    displayProgressBar("Compression", 1);
                else if ( auto Status = CMP_ProcessTexture(&MipSet, &MipSetCompressed, KernelOps, [](CMP_FLOAT fProgress, CMP_DWORD_PTR, CMP_DWORD_PTR) ->bool
                {
                    if (fProgress >= 100) 
                    {
                        s_ActualProgress++;
                        s_Updates=0;
                        fProgress=0;
                    }
                    else
                    {
                        s_Updates++;
                    }
                    
                    if ((s_Updates%20)==0)
                    {
                        float t       =  (fProgress / 100.f) / static_cast<float>(s_nMipMaps);
                        s_total       =  (s_ActualProgress / static_cast<float>(s_nMipMaps)) + t;
                        s_pBase->displayProgressBar( "Compression", s_total);
                    }

                    return CMP_OK;
                    }); Status != CMP_OK) throw(std::runtime_error("Unable to compress the texture"));

                // Make sure that we have reach 100%
                if (s_total<1)s_pBase->displayProgressBar("Compression", 1);

                CMP_FreeMipSet(&MipSet);
            }
        }

        //
        // Serialize DDS texture (Only for debug mode... since we are using xbmp for the final texture)
        //
        if (m_DebugType == debug_type::D1)
        {
            // Force the DDS file to serialize wih the DX10 Header (Only for gamma textures)
            if (m_Descriptor.m_bSRGB) MipSetCompressed.m_dwFourCC = CMP_MAKEFOURCC('D', 'X', '1', '0');
            auto filename = std::format(L"{}\\FinalImage.dds", m_ResourceLogPath );

            if (auto cmp_status = CMP_SaveTexture( xstrtool::To(filename).c_str(), &MipSetCompressed); cmp_status != CMP_OK)
                throw(std::runtime_error("Unable to export the texture"));

            //  
            // HACK: Hack to convert to sRGB since compressonator does not support it...
            //
            if (m_Descriptor.m_bSRGB)
            {
                constexpr static auto ToSRGB = []() consteval ->auto
                {
                    std::array< std::uint32_t, static_cast<std::int32_t>(xtexture_rsc::compression_format::count_v) > Array = { 0 };
                    Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RGB_BC1)]             = 72;   // DDSFile::DXGIFormat::BC1_UNorm_SRGB
                    Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RGBA_BC1_A1)]         = 72;   // DDSFile::DXGIFormat::BC1_UNorm_SRGB
                    Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RGBA_BC3_A8)]         = 78;   // DDSFile::DXGIFormat::BC3_UNorm_SRGB
                    Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RGBA_BC7)]            = 99;   // DDSFile::DXGIFormat::BC7_UNorm_SRGB
                    Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RGBA_UNCOMPRESSED)]   = 29;   // DDSFile::DXGIFormat::R8G8B8A8_UNorm_SRGB
                    return Array;
                }();

                if(auto NewFormat = ToSRGB[static_cast<std::int32_t>(m_Descriptor.m_Compression)]; NewFormat)
                {
                    // IF it suposed to have gamma make sure to convert it to sRGB
                    FILE* fp = nullptr;
                        
                    if( auto Err = _wfopen_s( &fp, filename.c_str(), L"r+b"); Err != 0 || fp == nullptr)
                    {
                        std::array<wchar_t, 256> errMsg;
                        if (_wcserror_s(errMsg.data(), errMsg.size(), Err) == 0)
                        {
                            xerr::LogMessage<state::FAILURE>(std::format("Unable to reload the Debug dds: {}, {}", Err, xstrtool::To(errMsg.data())));
                        }
                        else
                        {
                            xerr::LogMessage<state::FAILURE>(std::format("Unable to reload the Debug dds, system unknown error: {}", Err));
                        }

                        throw(std::runtime_error("Unable to reload the Debug dds..."));
                    }
                        

                    // in the DDS file offset to dxgiFormat part of the DX10 header
                    if (-1 == fseek(fp, 128, SEEK_SET))        
                        throw(std::runtime_error("Unable to reload the Debug dds..."));

                    if (1 != fwrite(&NewFormat, 4, 1, fp))
                        throw(std::runtime_error("Unable to reload the Debug dds..."));

                    fclose(fp);
                }
            }
        }

        //
        // Convert from Mipset to xbitmap
        //
        static constexpr auto DescriptorBitmapFormatToxBitmap = []() consteval ->auto
        {
            std::array< xbitmap::format, static_cast<std::int32_t>(xtexture_rsc::compression_format::count_v) > Array = { xbitmap::format::XCOLOR_END };
            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RGB_BC1)]             = xbitmap::format::BC1_4RGB;
            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RGBA_BC1_A1)]         = xbitmap::format::BC1_4RGBA1;
            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RGBA_BC3_A8)]         = xbitmap::format::BC3_8RGBA;
            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::R_BC4)]               = xbitmap::format::BC4_4R;
            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RG_BC5)]              = xbitmap::format::BC5_8RG;
            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RGB_UHDR_BC6)]        = xbitmap::format::BC6H_8RGB_UFLOAT;
            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RGB_SHDR_BC6)]        = xbitmap::format::BC6H_8RGB_SFLOAT;
            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RGBA_BC7)]            = xbitmap::format::BC7_8RGBA;
            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::RGBA_UNCOMPRESSED)]   = xbitmap::format::XCOLOR;
            Array[static_cast<std::int32_t>(xtexture_rsc::compression_format::R_UNCOMPRESSED)]      = xbitmap::format::R8;
            return Array;
        }();

        if (DescriptorBitmapFormatToxBitmap[static_cast<std::int32_t>(m_Descriptor.m_Compression)] == xbitmap::format::XCOLOR_END)
            throw(std::runtime_error("Unable to convert the texture to xbitmap"));

        //
        // Set up the Final xBitmap
        //
        {
            //
            // Set up the actual Final xBitmap
            //
            {
                const auto CompressTotalMips = MipSetCompressed.m_nMipLevels * m_Bitmaps[0].getFaceCount();

                // Compute total memory require for the texture
                std::uint32_t TotalTexelByteSize = 0;
                for ( int i=0; i< CompressTotalMips; i ++ )
                {
                    TotalTexelByteSize += MipSetCompressed.m_pMipLevelTable[i]->m_dwLinearSize;
                }

                std::uint32_t FaceTexelByteSize = 0;
                for (int i = 0; i < CompressTotalMips; i += m_Bitmaps[0].getFaceCount())
                {
                    FaceTexelByteSize += MipSetCompressed.m_pMipLevelTable[i]->m_dwLinearSize;
                }

                assert( [&]{auto total = FaceTexelByteSize * m_Bitmaps[0].getFaceCount(); return total  == TotalTexelByteSize; }()  );

                const auto MipTableSize = sizeof(xbitmap::mip) * MipSetCompressed.m_nMipLevels;
                std::unique_ptr<std::byte[]> TextureData = std::make_unique<std::byte[]>(MipTableSize + TotalTexelByteSize);

                // Set the mip table as well
                {
                    auto            pMipTable = reinterpret_cast<xbitmap::mip*>(TextureData.get());
                    int             CurOffset = 0;
                    for (int i = 0, j=0; i < CompressTotalMips; i+= m_Bitmaps[0].getFaceCount(), j++ )
                    {
                        // Handle copying the mip data
                        const auto& Mip = *MipSetCompressed.m_pMipLevelTable[i];

                        // Handle the mip table
                        pMipTable[j].m_Offset = CurOffset;

                        // Update the trackers
                        CurOffset += Mip.m_dwLinearSize;
                    }
                }

                //
                // Set the final data structure
                //
                m_FinalBitmap.setup
                ( static_cast<std::uint32_t>(MipSetCompressed.m_nWidth)
                , static_cast<std::uint32_t>(MipSetCompressed.m_nHeight)
                , m_Descriptor.m_Compression == xtexture_rsc::compression_format::RGBA_UNCOMPRESSED ? m_Bitmaps[0].getFormat() : DescriptorBitmapFormatToxBitmap[static_cast<std::int32_t>(m_Descriptor.m_Compression)]
                , static_cast<std::uint64_t>(TotalTexelByteSize / (m_Bitmaps[0].isCubemap()?6:1))
                , { reinterpret_cast<std::byte*>(TextureData.release()), static_cast<std::uint64_t>(MipTableSize + TotalTexelByteSize) }
                , true
                , MipSetCompressed.m_nMipLevels
                , 1
                , m_Bitmaps[0].isCubemap()
                );

                //
                // Make sure the final xbitmap has all the basics setup
                //
                m_FinalBitmap.setColorSpace(m_Descriptor.m_bSRGB ? xbitmap::color_space::SRGB : xbitmap::color_space::LINEAR);
                m_FinalBitmap.setUWrapMode(m_Bitmaps[0].getUWrapMode());
                m_FinalBitmap.setVWrapMode(m_Bitmaps[0].getVWrapMode());

                //
                // Upgrade formats for Normals maps when required
                //
                if (m_Descriptor.m_UsageType == xtexture_rsc::usage_type::TANGENT_NORMAL)
                {
                    // These two formats require special decoding...
                         if (m_FinalBitmap.getFormat() == xbitmap::format::BC3_8RGBA) m_FinalBitmap.setFormat(xbitmap::format::BC3_81Y0X_NORMAL);
                    else if (m_FinalBitmap.getFormat() == xbitmap::format::BC5_8RG)   m_FinalBitmap.setFormat(xbitmap::format::BC5_8YX_NORMAL);
                }
            }

            //
            // Copy the actual data to our final bitmap
            //
            for ( int iFace =0; iFace < m_FinalBitmap.getFaceCount(); iFace++ )
            {
                for( int iMip = 0; iMip < m_FinalBitmap.getMipCount(); iMip++  )
                {
                    auto  xBmpData = m_FinalBitmap.getMip<std::byte>(iMip, iFace);
                    auto& ComPress = *MipSetCompressed.m_pMipLevelTable[iMip * m_FinalBitmap.getFaceCount() + iFace ];

                    assert( ComPress.m_dwLinearSize == xBmpData.size() );

                    // Handle copying the mip data
                    memcpy(xBmpData.data(), ComPress.m_pbData, ComPress.m_dwLinearSize);
                }
            }
        }

        CMP_FreeMipSet(&MipSetCompressed);
    }

    //---------------------------------------------------------------------------------------------

    virtual ~implementation()
    {
        if (m_pDDSData != nullptr)
            crn_free_block(m_pDDSData);
    }

    //---------------------------------------------------------------------------------------------

    void Serialize(const std::wstring_view FilePath)
    {
        //
        // The texture file, version 2 (xtexture_file.h): the resource file with the tail (mips of 128x128 and below) and its ".1"
        // with the bigger mips - the runtime loads the tail first, the rest later (streaming)
        //
        const auto Part1Path = std::format(L"{}.1", FilePath);
        const auto Level     =   m_OptimizationType == optimization_type::O0 ? xserializer::compression_level::FAST
                               : m_OptimizationType == optimization_type::O1 ? xserializer::compression_level::MEDIUM
                               : xserializer::compression_level::HIGH;
        // Super compression BASIS_UASTC: the file stores the mips' UASTC blocks (an xbitmap of BC7's geometry - the same 16 bytes per
        // block - with the texture's flags), the runtime transcodes them into m_FinalBitmap's format
        xbitmap UASTC;
        if (!m_UASTC.empty())
        {
            const int nMips = m_FinalBitmap.getMipCount(), nFaces = m_FinalBitmap.getFaceCount();
            std::size_t FaceSize = 0;
            for (int m = 0; m < nMips; ++m) FaceSize += m_UASTC[std::size_t(m) * nFaces].size();
            const std::size_t Size = nMips * sizeof(std::int32_t) + FaceSize * nFaces;
            auto* pData = new std::byte[Size];
            auto* pOffset = reinterpret_cast<std::int32_t*>(pData);
            for (int m = 0, Offset = 0; m < nMips; Offset += static_cast<int>(m_UASTC[std::size_t(m) * nFaces].size()), ++m) pOffset[m] = Offset;
            for (int f = 0; f < nFaces; ++f)
                for (int m = 0; m < nMips; ++m)
                {
                    const auto& U = m_UASTC[std::size_t(m) * nFaces + f];
                    std::memcpy(pData + nMips * sizeof(std::int32_t) + f * FaceSize + pOffset[m], U.data(), U.size());
                }
            UASTC.setup(m_FinalBitmap.getWidth(), m_FinalBitmap.getHeight(), xbitmap::format::BC7_8RGBA, FaceSize, { pData, Size }, true, nMips, 1, m_FinalBitmap.isCubemap());
            const auto Format = UASTC.getFormat();
            UASTC.m_Flags = m_FinalBitmap.m_Flags; UASTC.m_Flags.m_bOwnsMemory = true; UASTC.m_ClampColor = m_FinalBitmap.m_ClampColor;
            UASTC.setFormat(Format);
        }
        if ( auto Err = m_UASTC.empty() ? xtexture_file::Save(m_FinalBitmap, FilePath, Part1Path, Level)
                                        : xtexture_file::Save(UASTC, FilePath, Part1Path, Level, m_StoredEncoding, m_FinalBitmap.getFormat()); Err )
        {
            throw(std::runtime_error( std::string(Err.getMessage()) ));
        }

        //
        // Verify this can be loaded, and that it is the texture we wrote
        //
        if( m_DebugType == debug_type::Dz )
        {
            xtexture_file::loaded Loaded;
            if (auto Err = xtexture_file::Load(FilePath, Part1Path, Loaded); Err)
                throw(std::runtime_error( std::string( Err.getMessage() ) ));

            // (UASTC: what reads back is the transcode - another encoder's blocks than m_FinalBitmap's: the same texture, not the same bytes)
            const auto& B = Loaded.m_Bitmap;
            if ( B.getWidth() != m_FinalBitmap.getWidth() || B.getHeight() != m_FinalBitmap.getHeight() || B.getMipCount() != m_FinalBitmap.getMipCount()
              || B.getFaceCount() != m_FinalBitmap.getFaceCount() || B.getFormat() != m_FinalBitmap.getFormat() || B.m_Flags.m_Value != (m_FinalBitmap.m_Flags.m_Value & ~std::uint16_t{1 << 1})
              || B.getFrameSize() != m_FinalBitmap.getFrameSize()
              || (m_UASTC.empty() && std::memcmp(B.getMip<std::byte>(0).data(), m_FinalBitmap.getMip<std::byte>(0).data(), m_FinalBitmap.getFrameSize())) )
                throw(std::runtime_error("The texture file does not read back as written"));
        }
    }
};

//---------------------------------------------------------------------------------------------

namespace xtexture_compiler
{
    std::unique_ptr<instance> instance::Create( void )
    {
        return std::make_unique<implementation>();
    }
}

