// SPDX-License-Identifier: LGPL-2.1-only
//
// vitreo_mf_test_media_dump [--variant N | --m5 | --m7] OUTDIR Writes the
// test-media manifest (mf_test_media.hpp) for the winoracle probes
// (tools/oracle_probe/run_mf_m3_probes.sh --media-dir).

#include "mf_test_containers.hpp"
#include "mf_test_media.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

int main(int argc, char** argv) {
    int variant = 0;
    bool m5 = false, m7 = false;
    std::string dir;
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--variant") && i + 1 < argc) variant = std::atoi(argv[++i]);
        else if (!std::strcmp(argv[i], "--m5")) m5 = true;
        else if (!std::strcmp(argv[i], "--m7")) m7 = true;
        else dir = argv[i];
    }
    if (m5 && !dir.empty()) {
        // The container files of mf_m5_source_probe and their .facts.
        if (!vitreo::mediatest::write_containers(dir)) {
            std::fprintf(stderr, "write_containers %s failed\n", dir.c_str());
            return 1;
        }
        std::printf("wrote %zu containers to %s\n", vitreo::mediatest::container_names().size(), dir.c_str());
        return 0;
    }
    if (m7 && !dir.empty()) {
        // The 720p / 1080p D3D-mode streams of mf_m7_d3d_probe.
        if (!vitreo::mediatest::write_streams(dir, vitreo::mediatest::m7_stream_names(), 0)) {
            std::fprintf(stderr, "write_streams %s failed\n", dir.c_str());
            return 1;
        }
        std::printf("wrote %zu streams to %s\n", vitreo::mediatest::m7_stream_names().size(), dir.c_str());
        return 0;
    }
    if (dir.empty()) {
        std::fprintf(stderr, "usage: vitreo_mf_test_media_dump [--variant N | --m5 | --m7] OUTDIR\n");
        return 2;
    }
    if (!vitreo::mediatest::write_manifest(dir, variant)) {
        std::fprintf(stderr, "write_manifest %s failed\n", dir.c_str());
        return 1;
    }
    std::printf("wrote %zu streams to %s (variant %d)\n", vitreo::mediatest::manifest_names().size(), dir.c_str(),
                variant);
    return 0;
}
