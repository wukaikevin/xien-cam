#include <iostream>
#include <fstream>
#include <string>
#include <vector>
#include <memory>
#include <chrono>
#include <thread>
#include <mutex>
#include <queue>
#include <atomic>
#include <windows.h>
#include <mmsystem.h>
#include <csignal>
#include <condition_variable>
#include <deque>
#include <map>
#include <algorithm>

#ifdef _WIN32
#include <io.h>
#include <fcntl.h>
#else
#include <unistd.h>
#endif

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libavutil/time.h>
#include <libswscale/swscale.h>
#include <libswresample/swresample.h>
#include <libavutil/hwcontext.h>
#include <libavcodec/avcodec.h>
}

#include "./queue/share_queue_write.h"

class UniversalStreamPlayer;

static UniversalStreamPlayer* g_player_instance = nullptr;

class HardwareAccelerationManager {
private:
    std::vector<std::string> available_devices_;
    
public:
    HardwareAccelerationManager() {
        initialize_available_devices();
    }
    
    void initialize_available_devices() {
        std::cout << "扫描硬件加速设备..." << std::endl;
        
        std::vector<AVHWDeviceType> device_types = {
            AV_HWDEVICE_TYPE_D3D11VA,
            AV_HWDEVICE_TYPE_CUDA,
            AV_HWDEVICE_TYPE_DXVA2
        };
        
        for (auto device_type : device_types) {
            const char* device_name = av_hwdevice_get_type_name(device_type);
            std::cout << "检测设备: " << device_name << "..." << std::flush;
            
            if (quick_device_check(device_type)) {
                std::cout << " ✓ 可用" << std::endl;
                available_devices_.push_back(device_name);
            } else {
                std::cout << " ✗ 不可用" << std::endl;
            }
        }
        
        std::cout << "找到 " << available_devices_.size() << " 个可用设备" << std::endl;
    }
    
    bool quick_device_check(AVHWDeviceType device_type) {
        AVBufferRef* device_ref = nullptr;
        
        auto start_time = std::chrono::steady_clock::now();
        std::atomic<bool> detection_done{false};
        std::atomic<bool> device_available{false};
        
        std::thread detection_thread([&]() {
            int ret = av_hwdevice_ctx_create(&device_ref, device_type, nullptr, nullptr, 0);
            if (ret == 0 && device_ref) {
                device_available.store(true);
                av_buffer_unref(&device_ref);
            }
            detection_done.store(true);
        });
        
        while (!detection_done.load()) {
            auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start_time);
            if (elapsed.count() > 500) {
                detection_thread.detach();
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        
        if (detection_thread.joinable()) {
            detection_thread.join();
        }
        
        return device_available.load();
    }
    
    std::string get_best_available_device() {
        if (!available_devices_.empty()) {
            std::cout << "选择硬件设备: " << available_devices_[0] << std::endl;
            return available_devices_[0];
        }
        std::cout << "无可用硬件设备，使用软件解码" << std::endl;
        return "";
    }
    
    static AVPixelFormat get_sw_format_for_hw_device(AVHWDeviceType device_type) {
        switch (device_type) {
            case AV_HWDEVICE_TYPE_D3D11VA:
            case AV_HWDEVICE_TYPE_DXVA2:
            case AV_HWDEVICE_TYPE_CUDA:
                return AV_PIX_FMT_NV12;
            default:
                return AV_PIX_FMT_YUV420P;
        }
    }
};

// 音频缓冲区结构，包含时间戳信息
struct AudioBuffer {
    std::vector<uint8_t> data;
    double pts;  // 播放时间戳
    double duration;  // 持续时间（秒）
};

class VideoFirstAudioPlayer {
private:
    HWAVEOUT hWaveOut;
    WAVEFORMATEX wfx;
    std::vector<WAVEHDR> buffers;
    std::vector<std::vector<uint8_t>> audio_data;
    std::mutex audio_mutex_;
    int current_buffer;
    bool initialized_;

    // 音频同步相关 - 使用硬件位置实现精准同步
    std::deque<AudioBuffer> audio_queue_;
    std::condition_variable audio_cv_;

    // 硬件播放位置追踪
    struct AudioClock {
        double base_pts = 0.0;           // 基准PTS
        uint64_t base_hw_position = 0;   // 基准时硬件位置(采样数)
        bool initialized = false;
        double drift_compensation = 0.0; // 漂移补偿(秒)

        void reset() {
            base_pts = 0.0;
            base_hw_position = 0;
            initialized = false;
            drift_compensation = 0.0;
        }
    } audio_clock_;

    int sample_rate_;
    int channels_;
    double total_bytes_written_ = 0.0;   // 累计写入字节数

public:
    VideoFirstAudioPlayer() : hWaveOut(nullptr), current_buffer(0), initialized_(false),
                             sample_rate_(0), channels_(0), total_bytes_written_(0.0) {}
    
    ~VideoFirstAudioPlayer() { cleanup(); }
    
    bool initialize(int sample_rate, int channels) {
        sample_rate_ = sample_rate;
        channels_ = channels;
        std::cout << "初始化音频: " << sample_rate << "Hz, " << channels << "声道" << std::endl;

        wfx.wFormatTag = WAVE_FORMAT_PCM;
        wfx.nChannels = channels;
        wfx.nSamplesPerSec = sample_rate;
        wfx.wBitsPerSample = 16;
        wfx.nBlockAlign = channels * 2;
        wfx.nAvgBytesPerSec = sample_rate * wfx.nBlockAlign;
        wfx.cbSize = 0;
        
        if (waveOutOpen(&hWaveOut, WAVE_MAPPER, &wfx, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR) {
            std::cerr << "无法打开音频设备" << std::endl;
            return false;
        }
        
        // 增加缓冲区：每个50ms，共16个 = 800ms总缓冲
        int buffer_size = (sample_rate * channels * 2) / 20;
        const int buffers_count = 16;
        
        buffers.resize(buffers_count);
        audio_data.resize(buffers_count);
        
        for (int i = 0; i < buffers_count; i++) {
            audio_data[i].resize(buffer_size, 0);
            buffers[i].lpData = (LPSTR)audio_data[i].data();
            buffers[i].dwBufferLength = buffer_size;
            buffers[i].dwFlags = 0;
            if (waveOutPrepareHeader(hWaveOut, &buffers[i], sizeof(WAVEHDR)) != MMSYSERR_NOERROR) {
                std::cerr << "无法准备音频缓冲区" << std::endl;
                return false;
            }
        }
        
        initialized_ = true;
        std::cout << "音频初始化成功" << std::endl;
        return true;
    }
    
    void queue_audio(const uint8_t* data, size_t size, double pts) {
        if (!initialized_ || !data || size == 0) return;

        std::lock_guard<std::mutex> lock(audio_mutex_);

        // 初始化音频时钟基准（使用真实硬件位置）
        if (!audio_clock_.initialized) {
            audio_clock_.base_pts = pts;
            audio_clock_.base_hw_position = get_current_hardware_position();
            audio_clock_.initialized = true;
            total_bytes_written_ = 0.0;
            std::cout << "音频时钟初始化: base_pts=" << audio_clock_.base_pts
                      << ", base_hw_pos=" << audio_clock_.base_hw_position << std::endl;
        }

        // 计算音频持续时间（秒）
        double duration = static_cast<double>(size) / (wfx.nAvgBytesPerSec);

        // 将音频数据加入队列
        AudioBuffer buffer;
        buffer.data.assign(data, data + size);
        buffer.pts = pts;
        buffer.duration = duration;
        audio_queue_.push_back(std::move(buffer));

        // 适度写入音频：每次尝试写入最多2个缓冲区
        // 避免音频缓冲过度累积
        size_t bytes_written = write_queued_audio_nonblocking(2);
        total_bytes_written_ += bytes_written;
    }

    // 获取当前音频时钟时间（用于视频同步）
    // 使用真实硬件播放位置计算，实现精准同步
    double get_audio_clock() const {
        if (!audio_clock_.initialized) return 0.0;

        std::lock_guard<std::mutex> lock(const_cast<std::mutex&>(audio_mutex_));

        // 获取当前硬件播放位置（采样数）
        uint64_t current_hw_position = get_current_hardware_position();

        // 计算自基准点以来播放的采样数
        uint64_t samples_played;
        if (current_hw_position >= audio_clock_.base_hw_position) {
            samples_played = current_hw_position - audio_clock_.base_hw_position;
        } else {
            // 处理硬件位置回绕（32位计数器）
            samples_played = (UINT32_MAX - audio_clock_.base_hw_position) + current_hw_position;
        }

        // 转换为时间（秒）
        double seconds_played = static_cast<double>(samples_played) / sample_rate_;

        // 应用漂移补偿
        return audio_clock_.base_pts + seconds_played + audio_clock_.drift_compensation;
    }

    // 获取音频队列中的播放时间（等待播放的音频时长）
    double get_queued_audio_duration() const {
        std::lock_guard<std::mutex> lock(const_cast<std::mutex&>(audio_mutex_));
        double total_duration = 0.0;
        for (const auto& buffer : audio_queue_) {
            total_duration += buffer.duration;
        }
        return total_duration;
    }

    // 获取音频同步状态信息（用于调试）
    void print_sync_status() const {
        if (!audio_clock_.initialized) return;

        std::lock_guard<std::mutex> lock(const_cast<std::mutex&>(audio_mutex_));
        uint64_t hw_pos = get_current_hardware_position();
        double clock_time = get_audio_clock();
        double queued_duration = get_queued_audio_duration();

        std::cout << "[音频同步] 硬件位置=" << hw_pos
                  << ", 音频时钟=" << clock_time << "s"
                  << ", 队列缓冲=" << (queued_duration * 1000) << "ms"
                  << ", 已写入=" << (total_bytes_written_ / 1024.0) << "KB" << std::endl;
    }

    bool is_initialized() const { return initialized_; }

    void stop() {
        if (hWaveOut) {
            waveOutReset(hWaveOut);
        }
    }

private:
    // 获取当前硬件播放位置（采样数）
    // 使用waveOutGetPosition获取真实播放位置，不依赖估算
    uint64_t get_current_hardware_position() const {
        if (!hWaveOut) return 0;

        MMTIME mmtime;
        mmtime.wType = TIME_SAMPLES;
        mmtime.u.sample = 0;

        if (waveOutGetPosition(hWaveOut, &mmtime, sizeof(MMTIME)) == MMSYSERR_NOERROR) {
            if (mmtime.wType == TIME_SAMPLES) {
                return static_cast<uint64_t>(mmtime.u.sample);
            }
        }

        return 0;
    }

    // 非阻塞版本：最多写入 max_buffers 个缓冲区
    size_t write_queued_audio_nonblocking(int max_buffers) {
        size_t total_bytes = 0;
        int buffers_written = 0;

        while (!audio_queue_.empty() && buffers_written < max_buffers) {
            int free_buffer = -1;
            for (int i = 0; i < static_cast<int>(buffers.size()); i++) {
                int buffer_index = (current_buffer + i) % buffers.size();
                if (!(buffers[buffer_index].dwFlags & WHDR_INQUEUE)) {
                    free_buffer = buffer_index;
                    break;
                }
            }

            if (free_buffer == -1) {
                break;  // 没有空闲缓冲区
            }

            AudioBuffer& audio_buffer = audio_queue_.front();
            size_t size = audio_buffer.data.size();
            size_t buffer_capacity = buffers[free_buffer].dwBufferLength;

            // 如果当前音频块太大，分多次写入
            size_t write_size = std::min(size, buffer_capacity);

            memcpy(buffers[free_buffer].lpData, audio_buffer.data.data(), write_size);
            buffers[free_buffer].dwBufferLength = write_size;

            if (waveOutWrite(hWaveOut, &buffers[free_buffer], sizeof(WAVEHDR)) == MMSYSERR_NOERROR) {
                current_buffer = (free_buffer + 1) % buffers.size();
                total_bytes += write_size;
                buffers_written++;

                // 更新音频块的写入位置
                if (write_size >= size) {
                    audio_queue_.pop_front();
                } else {
                    audio_buffer.data.erase(audio_buffer.data.begin(), audio_buffer.data.begin() + write_size);
                    audio_buffer.duration = static_cast<double>(audio_buffer.data.size()) / wfx.nAvgBytesPerSec;
                }
            } else {
                break;
            }
        }
        return total_bytes;
    }

    // 返回实际写入的字节数（原有函数保留作为备用）
    size_t write_queued_audio() {
        size_t total_bytes = 0;
        while (!audio_queue_.empty()) {
            int free_buffer = -1;
            for (int i = 0; i < static_cast<int>(buffers.size()); i++) {
                int buffer_index = (current_buffer + i) % buffers.size();
                if (!(buffers[buffer_index].dwFlags & WHDR_INQUEUE)) {
                    free_buffer = buffer_index;
                    break;
                }
            }

            if (free_buffer == -1) {
                break;  // 没有空闲缓冲区
            }

            AudioBuffer& audio_buffer = audio_queue_.front();
            size_t size = audio_buffer.data.size();
            size_t buffer_capacity = buffers[free_buffer].dwBufferLength;

            // 如果当前音频块太大，分多次写入
            size_t write_size = std::min(size, buffer_capacity);

            memcpy(buffers[free_buffer].lpData, audio_buffer.data.data(), write_size);
            buffers[free_buffer].dwBufferLength = write_size;

            if (waveOutWrite(hWaveOut, &buffers[free_buffer], sizeof(WAVEHDR)) == MMSYSERR_NOERROR) {
                current_buffer = (free_buffer + 1) % buffers.size();
                total_bytes += write_size;

                // 更新音频块的写入位置
                if (write_size >= size) {
                    audio_queue_.pop_front();
                } else {
                    audio_buffer.data.erase(audio_buffer.data.begin(), audio_buffer.data.begin() + write_size);
                    audio_buffer.duration = static_cast<double>(audio_buffer.data.size()) / wfx.nAvgBytesPerSec;
                }
            } else {
                break;
            }
        }
        return total_bytes;
    }

    void cleanup() {
        if (hWaveOut) {
            waveOutReset(hWaveOut);
            for (auto& buffer : buffers) {
                if (buffer.lpData) {
                    waveOutUnprepareHeader(hWaveOut, &buffer, sizeof(WAVEHDR));
                }
            }
            waveOutClose(hWaveOut);
            hWaveOut = nullptr;
        }
        audio_queue_.clear();
        initialized_ = false;
        audio_clock_.reset();
        total_bytes_written_ = 0.0;
    }
};

class UniversalStreamPlayer {
private:
    AVFormatContext* format_ctx_ = nullptr;
    AVCodecContext* video_dec_ctx_ = nullptr;
    AVCodecContext* audio_dec_ctx_ = nullptr;
    SwsContext* sws_ctx_ = nullptr;
    SwsContext* hw_sws_ctx_ = nullptr;
    SwrContext* swr_ctx_ = nullptr;

    HardwareAccelerationManager hw_accel_mgr_;
    AVBufferRef* hw_device_ctx_ = nullptr;
    bool use_hw_acceleration_ = false;
    AVHWDeviceType hw_device_type_ = AV_HWDEVICE_TYPE_NONE;

    int video_stream_idx_ = -1;
    int audio_stream_idx_ = -1;

    int frame_count_ = 0;
    int audio_frame_count_ = 0;
    int dropped_frames_ = 0;  // 统计丢帧数

    double video_time_base_ = 0.0;
    double audio_time_base_ = 0.0;

    share_queue video_queue_;
    AVFrame* uyvy_frame_ = nullptr;
    uint8_t* uyvy_buffer_ = nullptr;
    bool video_queue_initialized_ = false;

    VideoFirstAudioPlayer audio_player_;
    bool running_ = false;

    AVDictionary* options_ = nullptr;
    std::string input_url_;
    double stream_start_time_ = 0.0;

    int original_width_ = 0;
    int original_height_ = 0;

    bool audio_initialized_ = false;

    std::chrono::steady_clock::time_point last_status_time_;
    std::atomic<int> total_frames_{0};

    // 音视频同步参数
    double audio_start_pts_ = 0.0;
    double video_start_pts_ = 0.0;
    double max_sync_delay_ = 0.200;
    double frame_duration_ = 0.0;
    const double AUDIO_BUFFER_TARGET = 0.200;
    const double AUDIO_BUFFER_MIN = 0.100;
    double last_audio_clock_update_ = 0.0;
    double cached_audio_clock_ = 0.0;

    // 帧率控制
    double last_frame_pts_ = 0.0;
    std::chrono::steady_clock::time_point last_frame_time_;

public:
    UniversalStreamPlayer() {
        g_player_instance = this;
        last_status_time_ = std::chrono::steady_clock::now();

        // 设置FFmpeg日志级别为警告
        av_log_set_level(AV_LOG_WARNING);
    }
    
    ~UniversalStreamPlayer() { 
        cleanup(); 
    }
    
    bool initialize(const std::string& input_url) {
        input_url_ = input_url;
        avformat_network_init();

        std::cout << "正在打开: " << input_url << std::endl;

        // 检测是否为管道输入
        bool is_pipe = (input_url == "pipe:");

        if (is_pipe) {
            std::cout << "检测到管道输入，配置从stdin读取..." << std::endl;

            // Windows下设置二进制模式
#ifdef _WIN32
            _setmode(_fileno(stdin), _O_BINARY);
#endif

            // 设置管道选项
            av_dict_set(&options_, "timeout", "1000000", 0);  // 1秒超时
        } else {
            // 设置更宽松的网络选项
            av_dict_set(&options_, "rw_timeout", "10000000", 0);
            av_dict_set(&options_, "stimeout", "10000000", 0);
            av_dict_set(&options_, "reconnect", "1", 0);
            av_dict_set(&options_, "buffer_size", "2048000", 0);
            av_dict_set(&options_, "max_delay", "500000", 0);
        }

        // 对于管道输入，使用"pipe:"协议；否则使用原始URL
        const char* url_to_open = is_pipe ? "pipe:" : input_url.c_str();

        int ret = avformat_open_input(&format_ctx_, url_to_open, nullptr, &options_);
        if (ret < 0) {
            char error_buf[256];
            av_strerror(ret, error_buf, sizeof(error_buf));
            std::cerr << "无法打开输入: " << error_buf << std::endl;
            return false;
        }

        std::cout << "正在分析流信息..." << std::endl;
        ret = avformat_find_stream_info(format_ctx_, nullptr);
        if (ret < 0) {
            std::cerr << "无法获取流信息" << std::endl;
            return false;
        }

        av_dump_format(format_ctx_, 0, input_url.c_str(), 0);

        if (!find_and_open_streams()) {
            std::cerr << "未找到可用的视频或音频流" << std::endl;
            return false;
        }

        if (!initialize_video_queue()) {
            std::cerr << "无法初始化视频队列" << std::endl;
            return false;
        }

        if (audio_dec_ctx_ && !audio_player_.initialize(audio_dec_ctx_->sample_rate, audio_dec_ctx_->ch_layout.nb_channels)) {
            std::cerr << "无法初始化音频播放器" << std::endl;
        } else if (audio_dec_ctx_) {
            audio_initialized_ = true;
        }

        std::cout << "初始化成功!" << std::endl;
        std::cout << "视频: " << video_dec_ctx_->width << "x" << video_dec_ctx_->height << std::endl;
        if (audio_dec_ctx_) {
            std::cout << "音频: " << audio_dec_ctx_->sample_rate << "Hz" << std::endl;
        }
        std::cout << "硬件加速: " << (use_hw_acceleration_ ? "启用" : "禁用") << std::endl;

        return true;
    }
    
    void process() {
        AVPacket* packet = av_packet_alloc();
        AVFrame* frame = av_frame_alloc();
        AVFrame* sw_frame = av_frame_alloc();

        if (!packet || !frame || !sw_frame) {
            std::cerr << "无法分配packet或frame" << std::endl;
            return;
        }

        try {
            running_ = true;
            stream_start_time_ = av_gettime() / 1000000.0;

            // 重置帧率控制变量
            last_frame_pts_ = 0.0;
            last_frame_time_ = std::chrono::steady_clock::time_point();

            // 初始化音频时钟缓存
            if (audio_initialized_) {
                cached_audio_clock_ = 0.0;  // 从0开始，让音频自然启动
            }

            // 计算帧持续时间
            AVStream* video_stream = format_ctx_->streams[video_stream_idx_];
            if (video_stream->avg_frame_rate.num > 0 && video_stream->avg_frame_rate.den > 0) {
                frame_duration_ = av_q2d(av_inv_q(video_stream->avg_frame_rate));
            } else {
                frame_duration_ = 1.0 / 30.0;  // 默认30fps
            }

            std::cout << "开始播放..." << std::endl;
            std::cout << "帧持续时间: " << (frame_duration_ * 1000) << "ms" << std::endl;

            while (running_) {
                int ret = av_read_frame(format_ctx_, packet);
                if (ret < 0) {
                    if (ret == AVERROR_EOF) {
                        std::cout << "播放结束" << std::endl;
                        break;
                    } else {
                        char error_buf[256];
                        av_strerror(ret, error_buf, sizeof(error_buf));
                        std::cerr << "读取错误: " << error_buf << std::endl;

                        if (input_url_.find("http") == 0 || input_url_.find("rtmp") == 0) {
                            std::this_thread::sleep_for(std::chrono::milliseconds(100));
                            continue;
                        }
                        break;
                    }
                }

                if (packet->stream_index == video_stream_idx_) {
                    process_video_packet_synced(packet, frame, sw_frame);
                } else if (audio_dec_ctx_ && packet->stream_index == audio_stream_idx_) {
                    process_audio_packet(packet, frame);
                }
                av_packet_unref(packet);

                if (frame_count_ % 100 == 0) {
                    auto now = std::chrono::steady_clock::now();
                    auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - last_status_time_).count();
                    if (elapsed >= 5) {
                        double audio_clock = audio_initialized_ ? audio_player_.get_audio_clock() : 0;
                        std::cout << "[状态] 视频: " << frame_count_ << "帧, 音频: " << audio_frame_count_
                                  << "帧, 音频时钟: " << audio_clock << "s"
                                  << ", 丢帧: " << dropped_frames_ << std::endl;
                        last_status_time_ = now;
                    }
                }
            }

        } catch (const std::exception& e) {
            std::cerr << "处理异常: " << e.what() << std::endl;
        } catch (...) {
            std::cerr << "未知异常发生" << std::endl;
        }

        running_ = false;
        av_frame_free(&sw_frame);
        av_frame_free(&frame);
        av_packet_free(&packet);

        std::cout << "播放完成 - 总视频帧: " << frame_count_ << ", 丢帧: " << dropped_frames_ << std::endl;
    }

    void stop() {
        running_ = false;
    }

    void emergency_cleanup() {
        std::cout << "紧急清理..." << std::endl;
        stop();
        cleanup();
    }

private:
    bool initialize_hardware_acceleration(AVCodecContext* codec_ctx, const AVCodec* codec) {
        std::cout << "检查硬件加速支持..." << std::endl;
        
        std::string best_device = hw_accel_mgr_.get_best_available_device();
        if (best_device.empty()) {
            return false;
        }
        
        hw_device_type_ = av_hwdevice_find_type_by_name(best_device.c_str());
        if (hw_device_type_ == AV_HWDEVICE_TYPE_NONE) {
            std::cerr << "未知设备类型: " << best_device << std::endl;
            return false;
        }
        
        int ret = av_hwdevice_ctx_create(&hw_device_ctx_, hw_device_type_, nullptr, nullptr, 0);
        if (ret < 0) {
            std::cerr << "无法创建硬件设备上下文: " << ret << std::endl;
            return false;
        }
        
        codec_ctx->hw_device_ctx = av_buffer_ref(hw_device_ctx_);
        if (!codec_ctx->hw_device_ctx) {
            std::cerr << "无法设置硬件设备到解码器" << std::endl;
            av_buffer_unref(&hw_device_ctx_);
            return false;
        }
        
        use_hw_acceleration_ = true;
        std::cout << "硬件加速启用: " << best_device << std::endl;
        
        return true;
    }
    
    bool find_and_open_streams() {
        video_stream_idx_ = av_find_best_stream(format_ctx_, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        if (video_stream_idx_ < 0) {
            std::cerr << "未找到视频流" << std::endl;
            return false;
        }
        
        audio_stream_idx_ = av_find_best_stream(format_ctx_, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
        
        std::cout << "找到视频流: " << video_stream_idx_ << std::endl;
        if (audio_stream_idx_ >= 0) {
            std::cout << "找到音频流: " << audio_stream_idx_ << std::endl;
        }
        
        if (!open_codec_context(&video_dec_ctx_, AVMEDIA_TYPE_VIDEO, video_stream_idx_)) {
            std::cerr << "无法打开视频解码器" << std::endl;
            return false;
        }
        
        if (audio_stream_idx_ >= 0) {
            if (!open_codec_context(&audio_dec_ctx_, AVMEDIA_TYPE_AUDIO, audio_stream_idx_)) {
                std::cerr << "无法打开音频解码器" << std::endl;
                audio_stream_idx_ = -1;
            }
        }
        
        AVStream* video_stream = format_ctx_->streams[video_stream_idx_];
        video_time_base_ = av_q2d(video_stream->time_base);
        
        if (audio_stream_idx_ >= 0) {
            AVStream* audio_stream = format_ctx_->streams[audio_stream_idx_];
            audio_time_base_ = av_q2d(audio_stream->time_base);
        }
        
        return true;
    }
    
    bool open_codec_context(AVCodecContext** dec_ctx, AVMediaType type, int stream_idx) {
        AVStream* stream = format_ctx_->streams[stream_idx];
        const AVCodec* codec = avcodec_find_decoder(stream->codecpar->codec_id);
        if (!codec) {
            std::cerr << "未找到解码器" << std::endl;
            return false;
        }
        
        *dec_ctx = avcodec_alloc_context3(codec);
        if (!*dec_ctx) {
            std::cerr << "无法分配解码器上下文" << std::endl;
            return false;
        }
        
        if (avcodec_parameters_to_context(*dec_ctx, stream->codecpar) < 0) {
            std::cerr << "无法复制编解码器参数" << std::endl;
            avcodec_free_context(dec_ctx);
            return false;
        }
        
        // 设置更保守的线程数
        (*dec_ctx)->thread_count = 4;
        (*dec_ctx)->thread_type = FF_THREAD_FRAME;
        
        if (type == AVMEDIA_TYPE_VIDEO) {
            original_width_ = (*dec_ctx)->width;
            original_height_ = (*dec_ctx)->height;
            
            // 强制启用硬件加速
            if (!initialize_hardware_acceleration(*dec_ctx, codec)) {
                std::cerr << "硬件加速初始化失败，但继续尝试" << std::endl;
            }
        }
        
        if (avcodec_open2(*dec_ctx, codec, nullptr) < 0) {
            std::cerr << "无法打开解码器" << std::endl;
            avcodec_free_context(dec_ctx);
            return false;
        }
        
        return true;
    }
    
    bool initialize_video_queue() {
        AVStream* video_stream = format_ctx_->streams[video_stream_idx_];

        original_width_ = video_dec_ctx_->width;
        original_height_ = video_dec_ctx_->height;

        calculate_scale_factor();

        double fps = 30.0;
        if (video_stream->avg_frame_rate.num > 0 && video_stream->avg_frame_rate.den > 0) {
            fps = av_q2d(video_stream->avg_frame_rate);
        }

        int interval = static_cast<int>(1000.0 / fps);

        std::cout << "视频队列: " << original_width_ << "x" << original_height_ << ", " << fps << "fps" << std::endl;

        // 先创建UYVY帧缓冲区
        if (!create_uyvy_frame()) {
            return false;
        }

        // 尝试创建共享队列
        int modes[] = {0, 1, 2, 3};
        bool queue_created = false;

        for (int mode : modes) {
            if (shared_queue_create(&video_queue_, mode, AV_PIX_FMT_UYVY422,
                                   original_width_, original_height_, interval, 10)) {
                std::cout << "共享队列创建成功，模式: " << mode << std::endl;
                queue_created = true;
                break;
            }
        }

        if (!queue_created) {
            std::cerr << "创建共享队列失败" << std::endl;
            return false;
        }

        // 设置推荐格式
        shared_queue_set_recommended_format(&video_queue_, original_width_, original_height_);

        video_queue_initialized_ = true;
        return true;
    }

    bool create_uyvy_frame() {
        // 手动分配UYVY帧缓冲区
        int buffer_size = av_image_get_buffer_size(AV_PIX_FMT_UYVY422, original_width_, original_height_, 1);
        if (buffer_size <= 0) {
            std::cerr << "计算缓冲区大小失败: " << buffer_size << std::endl;
            return false;
        }

        uyvy_buffer_ = (uint8_t*)av_malloc(buffer_size);
        if (!uyvy_buffer_) {
            std::cerr << "无法分配UYVY缓冲区" << std::endl;
            return false;
        }

        uyvy_frame_ = av_frame_alloc();
        if (!uyvy_frame_) {
            std::cerr << "无法分配UYVY帧" << std::endl;
            av_freep(&uyvy_buffer_);
            return false;
        }

        // 手动设置帧数据
        av_image_fill_arrays(uyvy_frame_->data, uyvy_frame_->linesize,
                           uyvy_buffer_, AV_PIX_FMT_UYVY422,
                           original_width_, original_height_, 1);

        uyvy_frame_->format = AV_PIX_FMT_UYVY422;
        uyvy_frame_->width = original_width_;
        uyvy_frame_->height = original_height_;

        std::cout << "分配UYVY帧缓冲区: " << buffer_size << " 字节" << std::endl;

        // 初始化转换上下文
        if (!initialize_sws_context()) {
            return false;
        }

        return true;
    }

    bool initialize_sws_context() {
        // 初始化软件帧转换器
        sws_ctx_ = sws_getContext(original_width_, original_height_, AV_PIX_FMT_YUV420P,
                                original_width_, original_height_, AV_PIX_FMT_UYVY422,
                                SWS_BILINEAR, nullptr, nullptr, nullptr);
        if (!sws_ctx_) {
            std::cerr << "无法创建软件帧转换上下文" << std::endl;
            return false;
        }

        // 初始化硬件帧转换器
        hw_sws_ctx_ = sws_getContext(original_width_, original_height_, AV_PIX_FMT_NV12,
                                   original_width_, original_height_, AV_PIX_FMT_UYVY422,
                                   SWS_BILINEAR, nullptr, nullptr, nullptr);
        if (!hw_sws_ctx_) {
            std::cerr << "无法创建硬件帧转换上下文" << std::endl;
        }

        return true;
    }

    void calculate_scale_factor() {
        // 直接使用原始分辨率，不做任何修改
        std::cout << "使用原始分辨率: " << original_width_ << "x" << original_height_ << std::endl;
    }
    
    // 新的同步视频包处理方法
    void process_video_packet_synced(AVPacket* packet, AVFrame* frame, AVFrame* sw_frame) {
        if (packet->stream_index != video_stream_idx_) return;

        int ret = avcodec_send_packet(video_dec_ctx_, packet);
        if (ret < 0) {
            char error_buf[256];
            av_strerror(ret, error_buf, sizeof(error_buf));
            std::cerr << "发送视频包失败: " << error_buf << std::endl;
            return;
        }

        while (true) {
            ret = avcodec_receive_frame(video_dec_ctx_, frame);
            if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) break;
            if (ret < 0) {
                char error_buf[256];
                av_strerror(ret, error_buf, sizeof(error_buf));
                std::cerr << "接收视频帧失败: " << error_buf << std::endl;
                break;
            }

            double frame_pts = calculate_frame_pts(frame, true);

            // 音视频同步逻辑 - 使用缓存的音频时钟减少开销
            if (audio_initialized_ && cached_audio_clock_ > 0) {
                double sync_diff = frame_pts - cached_audio_clock_;

                // 只在严重不同步时才丢帧（阈值提高到500ms）
                const double severe_drop_threshold = 0.500;
                if (sync_diff < -severe_drop_threshold) {
                    dropped_frames_++;
                    av_frame_unref(frame);
                    continue;
                }

                // 移除等待逻辑，让视频流畅播放
                // 如果视频超前太多，任其播放，依靠缓冲区自然调整
            }

            bool is_hw_frame = (frame->hw_frames_ctx != nullptr);
            AVFrame* frame_to_process = frame;

            if (is_hw_frame) {
                // 硬件帧处理
                int transfer_ret = av_hwframe_transfer_data(sw_frame, frame, 0);
                if (transfer_ret >= 0) {
                    sw_frame->pts = frame->pts;
                    sw_frame->pkt_dts = frame->pkt_dts;
                    sw_frame->width = frame->width;
                    sw_frame->height = frame->height;
                    sw_frame->format = HardwareAccelerationManager::get_sw_format_for_hw_device(hw_device_type_);
                    frame_to_process = sw_frame;
                } else {
                    std::cerr << "硬件帧下载失败: " << transfer_ret << std::endl;
                    av_frame_unref(frame);
                    continue;
                }
            }

            process_video_frame(frame_to_process, frame_pts, is_hw_frame);

            frame_count_++;
            total_frames_++;
            av_frame_unref(frame);
            if (is_hw_frame) {
                av_frame_unref(sw_frame);
            }
            break;
        }
    }

    // 保留原有的非同步方法作为备用
    void process_video_packet(AVPacket* packet, AVFrame* frame, AVFrame* sw_frame) {
        if (packet->stream_index != video_stream_idx_) return;
        
        int ret = avcodec_send_packet(video_dec_ctx_, packet);
        if (ret < 0) {
            char error_buf[256];
            av_strerror(ret, error_buf, sizeof(error_buf));
            std::cerr << "发送视频包失败: " << error_buf << std::endl;
            return;
        }
        
        while (true) {
            ret = avcodec_receive_frame(video_dec_ctx_, frame);
            if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) break;
            if (ret < 0) {
                char error_buf[256];
                av_strerror(ret, error_buf, sizeof(error_buf));
                std::cerr << "接收视频帧失败: " << error_buf << std::endl;
                break;
            }
            
            double frame_pts = calculate_frame_pts(frame, true);

            bool is_hw_frame = (frame->hw_frames_ctx != nullptr);
            AVFrame* frame_to_process = frame;
            
            if (is_hw_frame) {
                // 硬件帧处理
                int transfer_ret = av_hwframe_transfer_data(sw_frame, frame, 0);
                if (transfer_ret >= 0) {
                    sw_frame->pts = frame->pts;
                    sw_frame->pkt_dts = frame->pkt_dts;
                    sw_frame->width = frame->width;
                    sw_frame->height = frame->height;
                    sw_frame->format = HardwareAccelerationManager::get_sw_format_for_hw_device(hw_device_type_);
                    frame_to_process = sw_frame;
                } else {
                    std::cerr << "硬件帧下载失败: " << transfer_ret << std::endl;
                    av_frame_unref(frame);
                    continue;
                }
            }
            
            process_video_frame(frame_to_process, frame_pts, is_hw_frame);
            
            frame_count_++;
            total_frames_++;
            av_frame_unref(frame);
            if (is_hw_frame) {
                av_frame_unref(sw_frame);
            }
            break;
        }
    }
    
    void process_video_frame(AVFrame* frame, double frame_pts, bool is_hw_frame) {
        if (!video_queue_initialized_ || !uyvy_frame_ || !running_) return;

        if (!frame->data[0] || frame->width <= 0 || frame->height <= 0) {
            std::cerr << "无效的视频帧数据" << std::endl;
            return;
        }

        // 精确的帧率控制 - 基于系统时间
        static std::chrono::steady_clock::time_point first_frame_time;
        static double first_frame_pts = 0.0;
        static bool first_frame = true;

        if (first_frame) {
            first_frame_time = std::chrono::steady_clock::now();
            first_frame_pts = frame_pts;
            first_frame = false;
        } else {
            double pts_elapsed = frame_pts - first_frame_pts;

            auto current_time = std::chrono::steady_clock::now();
            auto system_elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                current_time - first_frame_time).count() / 1000000.0;

            if (system_elapsed < pts_elapsed) {
                double wait_time = pts_elapsed - system_elapsed;
                long wait_us = static_cast<long>(wait_time * 1000000);

                if (wait_us > 0 && wait_us < 1000000) {
                    std::this_thread::sleep_for(std::chrono::microseconds(wait_us));
                }
            }
        }

        SwsContext* current_sws_ctx = is_hw_frame ? hw_sws_ctx_ : sws_ctx_;
        if (!current_sws_ctx) {
            std::cerr << "没有可用的转换上下文" << std::endl;
            return;
        }

        int scale_ret = sws_scale(current_sws_ctx, frame->data, frame->linesize, 0,
                                 frame->height, uyvy_frame_->data, uyvy_frame_->linesize);
        if (scale_ret > 0) {
            uint32_t linesize[4] = {0};
            for (int i = 0; i < 4; i++) {
                linesize[i] = uyvy_frame_->linesize[i];
            }

            uint64_t timestamp_ms = static_cast<uint64_t>(frame_pts * 1000);
            shared_queue_push_video(&video_queue_, linesize, uyvy_frame_->width,
                                  uyvy_frame_->height, uyvy_frame_->data,
                                  timestamp_ms);

            last_frame_pts_ = frame_pts;
        } else {
            std::cerr << "视频帧转换失败: " << scale_ret << std::endl;
        }
    }
    
    double calculate_frame_pts(AVFrame* frame, bool is_video) {
        double time_base = is_video ? video_time_base_ : audio_time_base_;
        
        if (frame->pts != AV_NOPTS_VALUE) {
            return frame->pts * time_base;
        } else if (frame->pkt_dts != AV_NOPTS_VALUE) {
            return frame->pkt_dts * time_base;
        } else {
            return (av_gettime() / 1000000.0) - stream_start_time_;
        }
    }
    
    void process_audio_packet(AVPacket* packet, AVFrame* frame) {
        if (!audio_dec_ctx_ || packet->stream_index != audio_stream_idx_) return;
        
        int ret = avcodec_send_packet(audio_dec_ctx_, packet);
        if (ret < 0) {
            std::cerr << "发送音频包失败" << std::endl;
            return;
        }
        
        while (true) {
            ret = avcodec_receive_frame(audio_dec_ctx_, frame);
            if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) break;
            if (ret < 0) {
                std::cerr << "接收音频帧失败" << std::endl;
                break;
            }
            
            double frame_pts = calculate_frame_pts(frame, false);
            play_audio_frame(frame, frame_pts);
            
            audio_frame_count_++;
            av_frame_unref(frame);
            break;
        }
    }
    
    void play_audio_frame(AVFrame* frame, double frame_pts) {
        if (!audio_initialized_) return;

        std::vector<uint8_t> pcm_data = convert_audio_frame(frame);
        if (!pcm_data.empty()) {
            audio_player_.queue_audio(pcm_data.data(), pcm_data.size(), frame_pts);
        }
    }
    
    std::vector<uint8_t> convert_audio_frame(AVFrame* frame) {
        std::vector<uint8_t> pcm_data;
        
        if (!frame || !frame->data[0]) {
            return pcm_data;
        }
        
        try {
            if (frame->format == AV_SAMPLE_FMT_S16) {
                int data_size = av_samples_get_buffer_size(nullptr, frame->ch_layout.nb_channels, 
                                                         frame->nb_samples, AV_SAMPLE_FMT_S16, 1);
                if (data_size > 0) {
                    pcm_data.resize(data_size);
                    memcpy(pcm_data.data(), frame->data[0], data_size);
                }
            } else {
                if (!swr_ctx_) {
                    swr_ctx_ = swr_alloc();
                    av_opt_set_chlayout(swr_ctx_, "in_chlayout", &frame->ch_layout, 0);
                    av_opt_set_int(swr_ctx_, "in_sample_rate", frame->sample_rate, 0);
                    av_opt_set_sample_fmt(swr_ctx_, "in_sample_fmt", static_cast<AVSampleFormat>(frame->format), 0);
                    
                    AVChannelLayout out_chlayout = frame->ch_layout;
                    av_opt_set_chlayout(swr_ctx_, "out_chlayout", &out_chlayout, 0);
                    av_opt_set_int(swr_ctx_, "out_sample_rate", frame->sample_rate, 0);
                    av_opt_set_sample_fmt(swr_ctx_, "out_sample_fmt", AV_SAMPLE_FMT_S16, 0);
                    
                    if (swr_init(swr_ctx_) < 0) {
                        swr_free(&swr_ctx_);
                        return pcm_data;
                    }
                }
                
                int out_samples = swr_get_out_samples(swr_ctx_, frame->nb_samples);
                int out_size = av_samples_get_buffer_size(nullptr, frame->ch_layout.nb_channels, 
                                                        out_samples, AV_SAMPLE_FMT_S16, 1);
                if (out_size <= 0) {
                    return pcm_data;
                }
                
                pcm_data.resize(out_size);
                
                uint8_t* out_data = pcm_data.data();
                int result = swr_convert(swr_ctx_, &out_data, out_samples,
                                       (const uint8_t**)frame->data, frame->nb_samples);
                if (result > 0) {
                    int actual_size = av_samples_get_buffer_size(nullptr, frame->ch_layout.nb_channels, 
                                                               result, AV_SAMPLE_FMT_S16, 1);
                    if (actual_size > 0 && actual_size <= out_size) {
                        pcm_data.resize(actual_size);
                    } else {
                        pcm_data.clear();
                    }
                } else {
                    pcm_data.clear();
                }
            }
        } catch (const std::exception& e) {
            std::cerr << "音频转换异常: " << e.what() << std::endl;
            pcm_data.clear();
        }
        
        return pcm_data;
    }
    
    void cleanup() {
        running_ = false;
        audio_player_.stop();

        if (video_queue_initialized_) {
            shared_queue_write_close(&video_queue_);
            video_queue_initialized_ = false;
        }

        av_frame_free(&uyvy_frame_);
        av_freep(&uyvy_buffer_);

        if (hw_device_ctx_) {
            av_buffer_unref(&hw_device_ctx_);
            hw_device_ctx_ = nullptr;
        }

        sws_freeContext(sws_ctx_);
        sws_ctx_ = nullptr;

        sws_freeContext(hw_sws_ctx_);
        hw_sws_ctx_ = nullptr;

        swr_free(&swr_ctx_);
        swr_ctx_ = nullptr;

        avcodec_free_context(&video_dec_ctx_);
        avcodec_free_context(&audio_dec_ctx_);

        if (format_ctx_) {
            avformat_close_input(&format_ctx_);
            format_ctx_ = nullptr;
        }

        av_dict_free(&options_);
        avformat_network_deinit();

        // 重置同步参数
        audio_start_pts_ = 0.0;
        video_start_pts_ = 0.0;
        dropped_frames_ = 0;
        frame_count_ = 0;
        audio_frame_count_ = 0;

        if (g_player_instance == this) g_player_instance = nullptr;

        std::cout << "清理完成" << std::endl;
    }
};

void signal_handler(int signal) {
    std::cout << std::endl << "接收到信号 " << signal << ", 正在退出..." << std::endl;
    if (g_player_instance) {
        g_player_instance->emergency_cleanup();
    }
    std::exit(signal);
}

void setup_signal_handlers() {
    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);
}

#ifdef _WIN32
BOOL WINAPI console_handler(DWORD signal) {
    if (signal == CTRL_C_EVENT) {
        std::cout << std::endl << "接收到Ctrl+C，正在退出..." << std::endl;
        if (g_player_instance) {
            g_player_instance->emergency_cleanup();
        }
        std::exit(0);
    }
    return TRUE;
}

void setup_console_handler() {
    SetConsoleCtrlHandler(console_handler, TRUE);
}
#endif

void print_usage(const char* program_name) {
    std::cout << "用法: " << program_name << " <输入文件或URL>" << std::endl;
    std::cout << "       " << program_name << "           (从管道读取)" << std::endl;
    std::cout << std::endl;
    std::cout << "示例:" << std::endl;
    std::cout << "  " << program_name << " input.mp4" << std::endl;
    std::cout << "  " << program_name << " http://example.com/stream.m3u8" << std::endl;
    std::cout << std::endl;
    std::cout << "管道输入:" << std::endl;
    std::cout << "  ffmpeg -re -i input.mp4 -f mpeg - | " << program_name << std::endl;
    std::cout << "  ffmpeg -re -i input.mp4 -vf scale=1280:720 - | " << program_name << std::endl;
}

int main(int argc, char* argv[]) {
    SetConsoleOutputCP(65001);

    setup_signal_handlers();
#ifdef _WIN32
    setup_console_handler();
#endif

    std::string input_url;

    // 检测是否为管道输入
    bool is_pipe_input = false;

#ifdef _WIN32
    // Windows: 检测stdin是否是管道或重定向
    HANDLE hStdIn = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode;
    if (GetConsoleMode(hStdIn, &mode)) {
        // 是控制台输入，不是管道
        is_pipe_input = false;
    } else {
        // 不是控制台，可能是管道或文件
        DWORD type = GetFileType(hStdIn);
        if (type == FILE_TYPE_PIPE || type == FILE_TYPE_CHAR) {
            is_pipe_input = true;
        }
    }
#else
    // Linux/Unix: 检测stdin是否是管道
    if (isatty(STDIN_FILENO)) {
        is_pipe_input = false;
    } else {
        is_pipe_input = true;
    }
#endif

    if (argc < 2) {
        if (is_pipe_input) {
            // 管道输入，使用pipe:协议
            input_url = "pipe:";
        } else {
            print_usage(argv[0]);
            return 1;
        }
    } else {
        input_url = argv[1];
        // 如果明确指定为pipe:或-，则视为管道输入
        if (input_url == "pipe:" || input_url == "-") {
            is_pipe_input = true;
            input_url = "pipe:";
        }
    }

    std::cout << "视频播放器启动" << std::endl;
    if (is_pipe_input) {
        std::cout << "输入: 管道流（stdin）" << std::endl;
    } else {
        std::cout << "输入: " << input_url << std::endl;
    }

    try {
        UniversalStreamPlayer player;

        if (!player.initialize(input_url)) {
            std::cerr << "初始化失败" << std::endl;
            return 1;
        }
        
        player.process();
        std::cout << "播放完成" << std::endl;
        
    } catch (const std::exception& e) {
        std::cerr << "程序异常: " << e.what() << std::endl;
        return 1;
    }
    
    return 0;
}