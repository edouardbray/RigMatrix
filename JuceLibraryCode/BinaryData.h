/* =========================================================================================

   This is an auto-generated file: Any edits you make may be overwritten!

*/

#pragma once

namespace BinaryData
{
    extern const char*   RigMatrixIcon_svg;
    const int            RigMatrixIcon_svgSize = 57353;

    extern const char*   MANUAL_FR_html;
    const int            MANUAL_FR_htmlSize = 63419;

    extern const char*   MANUAL_EN_html;
    const int            MANUAL_EN_htmlSize = 57782;

    extern const char*   quickstart_first_rig_svg;
    const int            quickstart_first_rig_svgSize = 7845;

    extern const char*   arch_hierarchy_svg;
    const int            arch_hierarchy_svgSize = 6620;

    extern const char*   bpm_hierarchy_svg;
    const int            bpm_hierarchy_svgSize = 7090;

    extern const char*   looper6_studio_svg;
    const int            looper6_studio_svgSize = 11368;

    extern const char*   network_audio_routing_svg;
    const int            network_audio_routing_svgSize = 7526;

    extern const char*   fractal_famc_wiring_svg;
    const int            fractal_famc_wiring_svgSize = 6280;

    // Number of elements in the namedResourceList and originalFileNames arrays.
    const int namedResourceListSize = 9;

    // Points to the start of a list of resource names.
    extern const char* namedResourceList[];

    // Points to the start of a list of resource filenames.
    extern const char* originalFilenames[];

    // If you provide the name of one of the binary resource variables above, this function will
    // return the corresponding data and its size (or a null pointer if the name isn't found).
    const char* getNamedResource (const char* resourceNameUTF8, int& dataSizeInBytes);

    // If you provide the name of one of the binary resource variables above, this function will
    // return the corresponding original, non-mangled filename (or a null pointer if the name isn't found).
    const char* getNamedResourceOriginalFilename (const char* resourceNameUTF8);
}
