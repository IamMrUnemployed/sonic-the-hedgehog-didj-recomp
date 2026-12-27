#include "arm_cpu.h"
#include <windows.h>
#include <mmsystem.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <unordered_map>
#include <mutex>

#define STB_VORBIS_HEADER_ONLY
#include "stb_vorbis.c"

extern std::string hle_resolve_path(const char* guest_path);

struct DecodedClip {
    int sample_rate = 44100;
    int channels    = 2;
    std::vector<int16_t> samples; // interleaved stereo at 44100 Hz
};

struct ActiveVoice {
    bool     active    = false;
    bool     paused    = false;
    bool     loop      = false;
    bool     is_stream = false; // true if started via StartAudio (needs completion event)
    bool     is_music  = false;
    bool     is_prompt = false;
    uint32_t audio_id  = 0;
    int      volume    = 100;   // 0..100
    size_t   frame_pos = 0;
    const DecodedClip* clip = nullptr;
};

static std::mutex g_audio_mutex;
static std::unordered_map<std::string, DecodedClip> g_clip_cache;
static ActiveVoice g_voices[16];
static std::vector<uint32_t> g_finished_streams;
static uint32_t g_next_audio_id = 100;
static uint8_t  g_next_res_handle = 1;

static int g_master_vol = 100;
static int g_music_vol  = 70;
static int g_sfx_vol    = 100;

void audio_set_music_volume(int vol) {
    std::lock_guard<std::mutex> lock(g_audio_mutex);
    if (vol < 0) vol = 0;
    if (vol > 100) vol = 100;
    g_music_vol = vol;
}

void audio_set_master_volume(int vol) {
    std::lock_guard<std::mutex> lock(g_audio_mutex);
    if (vol < 0) vol = 0;
    if (vol > 100) vol = 100;
    g_master_vol = vol;
}

int audio_get_music_volume() {
    return g_music_vol;
}

int audio_get_master_volume() {
    return g_master_vol;
}

static HWAVEOUT g_wave_out = nullptr;
static HANDLE   g_audio_thread = nullptr;
static volatile bool g_audio_running = false;
static constexpr int AUDIO_SAMPLE_RATE = 44100;
static constexpr int AUDIO_BUF_FRAMES  = 1024;
static constexpr int AUDIO_NUM_BUFS    = 4;
static WAVEHDR g_wave_hdrs[AUDIO_NUM_BUFS];
static int16_t g_wave_bufs[AUDIO_NUM_BUFS][AUDIO_BUF_FRAMES * 2];

static std::string g_audio_base_path = "Audio/";

static const DecodedClip* load_or_get_clip(const std::string& guest_rel_path) {
    std::string full_path = hle_resolve_path((g_audio_base_path + guest_rel_path).c_str());
    {
        FILE* f = std::fopen(full_path.c_str(), "rb");
        if (!f) {
            full_path = hle_resolve_path(("Audio/" + guest_rel_path).c_str());
            f = std::fopen(full_path.c_str(), "rb");
            if (!f) {
                full_path = hle_resolve_path(guest_rel_path.c_str());
            } else {
                std::fclose(f);
            }
        } else {
            std::fclose(f);
        }
    }

    auto it = g_clip_cache.find(full_path);
    if (it != g_clip_cache.end()) {
        return &it->second;
    }

    int channels = 0, sr = 0;
    short* raw_pcm = nullptr;
    int num_frames = stb_vorbis_decode_filename(full_path.c_str(), &channels, &sr, &raw_pcm);
    DecodedClip clip;
    clip.sample_rate = AUDIO_SAMPLE_RATE;
    clip.channels    = 2;

    if (num_frames > 0 && raw_pcm && sr > 0 && channels > 0) {
        size_t out_frames = static_cast<size_t>(
            (static_cast<uint64_t>(num_frames) * AUDIO_SAMPLE_RATE) / static_cast<uint32_t>(sr)
        );
        if (out_frames == 0) out_frames = 1;
        clip.samples.resize(out_frames * 2u);
        for (size_t i = 0; i < out_frames; ++i) {
            size_t src_idx = (i * static_cast<size_t>(sr)) / AUDIO_SAMPLE_RATE;
            if (src_idx >= static_cast<size_t>(num_frames)) src_idx = static_cast<size_t>(num_frames - 1);
            int16_t L = raw_pcm[src_idx * channels + 0];
            int16_t R = (channels > 1) ? raw_pcm[src_idx * channels + 1] : L;
            clip.samples[i * 2u + 0] = L;
            clip.samples[i * 2u + 1] = R;
        }
        std::free(raw_pcm);
    } else {
        if (raw_pcm) std::free(raw_pcm);
        // Fallback 0.1s silence so completion events still fire cleanly
        clip.samples.resize((AUDIO_SAMPLE_RATE / 10) * 2, 0);
    }

    auto res = g_clip_cache.emplace(full_path, std::move(clip));
    return &res.first->second;
}

static uint64_t g_total_mixed_frames = 0;
static int32_t  g_peak_mixed_sample  = 0;

static void mix_audio_buffer(int16_t* out_stereo, int frames) {
    std::memset(out_stereo, 0, static_cast<size_t>(frames) * 2u * sizeof(int16_t));
    std::lock_guard<std::mutex> lock(g_audio_mutex);
    g_total_mixed_frames += static_cast<uint64_t>(frames);

    // Check if any question prompt/dialogue is currently actively playing
    bool prompt_active = false;
    for (const auto& v : g_voices) {
        if (v.active && !v.paused && v.is_prompt) {
            prompt_active = true;
            break;
        }
    }

    for (auto& v : g_voices) {
        if (!v.active || v.paused || !v.clip || v.clip->samples.empty()) continue;
        size_t total_frames = v.clip->samples.size() / 2u;
        int vol = v.volume;
        if (v.is_music) {
            vol = (vol * g_music_vol) / 100;
            // Duck background music down to 35% when a question prompt is speaking
            if (prompt_active) {
                vol = (vol * 35) / 100;
            }
        } else {
            vol = (vol * g_sfx_vol) / 100;
        }
        vol = (vol * g_master_vol) / 100;

        for (int f = 0; f < frames; ++f) {
            if (v.frame_pos >= total_frames) {
                if (v.loop) {
                    v.frame_pos = 0;
                } else {
                    v.active = false;
                    if (v.is_stream) {
                        g_finished_streams.push_back(v.audio_id);
                    }
                    break;
                }
            }
            int32_t sL = (static_cast<int32_t>(v.clip->samples[v.frame_pos * 2u + 0]) * vol) / 100;
            int32_t sR = (static_cast<int32_t>(v.clip->samples[v.frame_pos * 2u + 1]) * vol) / 100;
            int32_t dL = static_cast<int32_t>(out_stereo[f * 2 + 0]) + sL;
            int32_t dR = static_cast<int32_t>(out_stereo[f * 2 + 1]) + sR;
            if (dL > 32767) dL = 32767; else if (dL < -32768) dL = -32768;
            if (dR > 32767) dR = 32767; else if (dR < -32768) dR = -32768;
            out_stereo[f * 2 + 0] = static_cast<int16_t>(dL);
            out_stereo[f * 2 + 1] = static_cast<int16_t>(dR);
            int32_t absL = dL < 0 ? -dL : dL;
            if (absL > g_peak_mixed_sample) g_peak_mixed_sample = absL;
            v.frame_pos++;
        }
    }
}

static DWORD WINAPI audio_thread_proc(LPVOID) {
    while (g_audio_running) {
        bool any_queued = false;
        for (int i = 0; i < AUDIO_NUM_BUFS; ++i) {
            if (g_wave_hdrs[i].dwFlags & WHDR_DONE) {
                mix_audio_buffer(g_wave_bufs[i], AUDIO_BUF_FRAMES);
                waveOutWrite(g_wave_out, &g_wave_hdrs[i], sizeof(WAVEHDR));
                any_queued = true;
            }
        }
        if (!any_queued) {
            Sleep(5);
        }
    }
    return 0;
}

void audio_init() {
    if (g_audio_running) return;
    WAVEFORMATEX wfx = {};
    wfx.wFormatTag      = WAVE_FORMAT_PCM;
    wfx.nChannels       = 2;
    wfx.nSamplesPerSec  = AUDIO_SAMPLE_RATE;
    wfx.wBitsPerSample  = 16;
    wfx.nBlockAlign     = 4;
    wfx.nAvgBytesPerSec = AUDIO_SAMPLE_RATE * 4;

    if (waveOutOpen(&g_wave_out, WAVE_MAPPER, &wfx, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR) {
        g_wave_out = nullptr;
        return;
    }

    for (int i = 0; i < AUDIO_NUM_BUFS; ++i) {
        std::memset(&g_wave_hdrs[i], 0, sizeof(WAVEHDR));
        std::memset(g_wave_bufs[i], 0, sizeof(g_wave_bufs[i]));
        g_wave_hdrs[i].lpData         = reinterpret_cast<LPSTR>(g_wave_bufs[i]);
        g_wave_hdrs[i].dwBufferLength = sizeof(g_wave_bufs[i]);
        waveOutPrepareHeader(g_wave_out, &g_wave_hdrs[i], sizeof(WAVEHDR));
        waveOutWrite(g_wave_out, &g_wave_hdrs[i], sizeof(WAVEHDR));
    }

    g_audio_running = true;
    g_audio_thread = CreateThread(nullptr, 0, audio_thread_proc, nullptr, 0, nullptr);
}

void audio_shutdown() {
    g_audio_running = false;
    if (g_audio_thread) {
        WaitForSingleObject(g_audio_thread, 500);
        CloseHandle(g_audio_thread);
        g_audio_thread = nullptr;
    }
    if (g_wave_out) {
        waveOutReset(g_wave_out);
        for (int i = 0; i < AUDIO_NUM_BUFS; ++i) {
            waveOutUnprepareHeader(g_wave_out, &g_wave_hdrs[i], sizeof(WAVEHDR));
        }
        waveOutClose(g_wave_out);
        g_wave_out = nullptr;
    }
    std::printf("[AUDIO] Shutdown: mixed %llu stereo frames, peak PCM amplitude = %d\n",
        static_cast<unsigned long long>(g_total_mixed_frames), g_peak_mixed_sample);
    std::fflush(stdout);
}

void audio_update(ArmCPU& cpu) {
    // If waveOut wasn't opened (e.g. headless CI without audio device), advance voices on CPU
    if (!g_wave_out) {
        int16_t dummy[735 * 2];
        mix_audio_buffer(dummy, 735); // 1/60th sec at 44.1kHz
    }

    std::vector<uint32_t> finished;
    {
        std::lock_guard<std::mutex> lock(g_audio_mutex);
        if (!g_finished_streams.empty()) {
            finished.swap(g_finished_streams);
        }
    }

    // Notify TSoundPlayer::HandleEvent(TSoundPlayer::Get(), audio_id) at 0x000fa948
    for (uint32_t id : finished) {
        arm_call_func(cpu, 0x00128270u); // TSoundPlayer::Get()
        uint32_t sp_ptr = cpu.r[0];
        if (sp_ptr) {
            arm_call_func(cpu, 0x000fa948u, sp_ptr, id);
        }
    }
}

static uint32_t start_voice(const std::string& path, int vol, bool loop, bool is_stream) {
    const DecodedClip* clip = load_or_get_clip(path);
    std::lock_guard<std::mutex> lock(g_audio_mutex);
    uint32_t id = g_next_audio_id++;
    if (id == 0 || id == 0xFFFFFFFFu) id = g_next_audio_id++;

    int slot = -1;
    for (int i = 0; i < 16; ++i) {
        if (!g_voices[i].active) { slot = i; break; }
    }
    if (slot < 0) {
        // Steal non-looping slot first
        for (int i = 0; i < 16; ++i) {
            if (!g_voices[i].loop) { slot = i; break; }
        }
        if (slot < 0) slot = 0;
    }

    bool is_music = (path.find("Mus") != std::string::npos) || loop;
    bool is_prompt = (path.find("Prompt") != std::string::npos) ||
                     (path.find("L_LROM") != std::string::npos) ||
                     (path.find("L_BROM") != std::string::npos) ||
                     (path.find("CurGadget") != std::string::npos);

    g_voices[slot].active    = true;
    g_voices[slot].paused    = false;
    g_voices[slot].loop      = loop;
    g_voices[slot].is_stream = is_stream;
    g_voices[slot].is_music  = is_music;
    g_voices[slot].is_prompt = is_prompt;
    g_voices[slot].audio_id  = id;
    g_voices[slot].volume    = (vol < 0) ? 0 : (vol > 100 ? 100 : vol);
    g_voices[slot].frame_pos = 0;
    g_voices[slot].clip      = clip;
    return id;
}

bool audio_handle_call(ArmCPU& cpu, const char* name) {
    if (!name) return false;

    if (std::strcmp(name, "_ZN8LeapFrog4Brio9CAudioMPIC1EPKNS0_14IEventListenerE") == 0) {
        audio_init();
        // Set vtable pointer so ICoreMPI::IsValid() returns 1
        cpu.write32(cpu.r[0], 0x00190400u);
        return true;
    }
    if (std::strcmp(name, "_ZN8LeapFrog4Brio9CAudioMPID1Ev") == 0) {
        return true;
    }
    if (std::strcmp(name, "_ZN8LeapFrog4Brio9CAudioMPI20SetAudioResourcePathERKN4Glib7ustringE") == 0) {
        uint32_t path_str_obj = cpu.r[1];
        uint32_t cstr_addr = path_str_obj ? cpu.mem32(path_str_obj) : 0;
        const char* path = cstr_addr ? reinterpret_cast<const char*>(cpu.mem + (cstr_addr & GUEST_MEM_MASK)) : "";
        if (path && path[0]) {
            g_audio_base_path = path;
            if (g_audio_base_path.back() != '/' && g_audio_base_path.back() != '\\') {
                g_audio_base_path.push_back('/');
            }
        }
        cpu.r[0] = 0u;
        return true;
    }
    if (std::strcmp(name, "_ZN8LeapFrog4Brio9CAudioMPI17AcquireMidiPlayerEhPNS0_14IEventListenerEPh") == 0) {
        if (cpu.r[3]) cpu.write8(cpu.r[3], g_next_res_handle++);
        cpu.r[0] = 0u;
        return true;
    }
    if (std::strcmp(name, "_ZN8LeapFrog4Brio9CAudioMPI17ReleaseMidiPlayerEh") == 0 ||
        std::strcmp(name, "_ZN8LeapFrog4Brio9CAudioMPI12StopMidiFileEhh") == 0 ||
        std::strcmp(name, "_ZN8LeapFrog4Brio9CAudioMPI13PauseMidiFileEh") == 0 ||
        std::strcmp(name, "_ZN8LeapFrog4Brio9CAudioMPI14ResumeMidiFileEh") == 0) {
        cpu.r[0] = 0u;
        return true;
    }
    if (std::strcmp(name, "_ZN8LeapFrog4Brio9CAudioMPI13StartMidiFileEhRKN4Glib7ustringEhhPNS0_14IEventListenerEmm") == 0) {
        uint32_t path_str_obj = cpu.r[2];
        uint32_t cstr_addr = path_str_obj ? cpu.mem32(path_str_obj) : 0;
        const char* path = cstr_addr ? reinterpret_cast<const char*>(cpu.mem + (cstr_addr & GUEST_MEM_MASK)) : "";
        int vol = static_cast<int>(cpu.r[3] & 0xFFu);
        uint32_t sp = cpu.r[13];
        uint32_t flags_arg = cpu.mem32(sp + 8u);
        uint32_t opt_arg   = cpu.mem32(sp + 12u);
        bool loop = (flags_arg != 0) || (opt_arg == 2u);
        uint32_t id = start_voice(path, vol, loop, true);
        cpu.r[0] = id;
        return true;
    }
    if (std::strcmp(name, "_ZN8LeapFrog4Brio9CAudioMPI10StartAudioERKN4Glib7ustringEhhaPKNS0_14IEventListenerEmm") == 0 ||
        std::strcmp(name, "_ZN8LeapFrog4Brio9CAudioMPI10StartAudioERKNS0_5CPathEhhhPKNS0_14IEventListenerEbm") == 0) {
        uint32_t path_str_obj = cpu.r[1];
        uint32_t cstr_addr = path_str_obj ? cpu.mem32(path_str_obj) : 0;
        const char* path = cstr_addr ? reinterpret_cast<const char*>(cpu.mem + (cstr_addr & GUEST_MEM_MASK)) : "";
        int vol = static_cast<int>(cpu.r[2] & 0xFFu);
        uint32_t sp = cpu.r[13];
        uint32_t flags_arg = cpu.mem32(sp + 8u);
        uint32_t opt_arg   = cpu.mem32(sp + 12u);
        bool loop = (flags_arg != 0) || (opt_arg == 2u);
        uint32_t id = start_voice(path, vol, loop, true);
        cpu.r[0] = id;
        return true;
    }
    if (std::strcmp(name, "_ZN8LeapFrog4Brio9CAudioMPI9StopAudioEmh") == 0 ||
        std::strcmp(name, "_ZN8LeapFrog4Brio9CAudioMPI9StopAudioEjb") == 0) {
        uint32_t id = cpu.r[1];
        std::lock_guard<std::mutex> lock(g_audio_mutex);
        for (auto& v : g_voices) {
            if (v.active && v.audio_id == id) v.active = false;
        }
        cpu.r[0] = 0u;
        return true;
    }
    if (std::strcmp(name, "_ZN8LeapFrog4Brio9CAudioMPI10PauseAudioEm") == 0 ||
        std::strcmp(name, "_ZN8LeapFrog4Brio9CAudioMPI10PauseAudioEj") == 0) {
        uint32_t id = cpu.r[1];
        std::lock_guard<std::mutex> lock(g_audio_mutex);
        for (auto& v : g_voices) {
            if (v.active && v.audio_id == id) v.paused = true;
        }
        cpu.r[0] = 0u;
        return true;
    }
    if (std::strcmp(name, "_ZN8LeapFrog4Brio9CAudioMPI11ResumeAudioEm") == 0 ||
        std::strcmp(name, "_ZN8LeapFrog4Brio9CAudioMPI11ResumeAudioEj") == 0) {
        uint32_t id = cpu.r[1];
        std::lock_guard<std::mutex> lock(g_audio_mutex);
        for (auto& v : g_voices) {
            if (v.active && v.audio_id == id) v.paused = false;
        }
        cpu.r[0] = 0u;
        return true;
    }
    if (std::strcmp(name, "_ZN8LeapFrog4Brio9CAudioMPI14SetAudioVolumeEmh") == 0 ||
        std::strcmp(name, "_ZN8LeapFrog4Brio9CAudioMPI14SetAudioVolumeEjh") == 0) {
        uint32_t id = cpu.r[1];
        int vol = static_cast<int>(cpu.r[2] & 0xFFu);
        std::lock_guard<std::mutex> lock(g_audio_mutex);
        for (auto& v : g_voices) {
            if (v.active && v.audio_id == id) {
                v.volume = (vol < 0) ? 0 : (vol > 100 ? 100 : vol);
            }
        }
        cpu.r[0] = 0u;
        return true;
    }

    return false;
}
