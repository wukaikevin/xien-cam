# xien-cam

Windows虚拟摄像头程序，支持将视频流推送到OBS虚拟摄像头。

## 功能特性

- ✅ 支持多种输入格式（MP4, TS, HLS流等）
- ✅ 支持管道输入（与ffmpeg配合使用）
- ✅ 硬件加速解码（D3D11VA）
- ✅ 音视频同步
- ✅ 使用原始视频分辨率，不进行缩放

## 使用方法

### 直接播放文件

```bash
v_cam_mic.exe input.mp4
```

### 播放网络流

```bash
v_cam_mic.exe http://example.com/stream.m3u8
```

### 管道输入（与ffmpeg配合）

#### 基本用法
```bash
ffmpeg -re -i input.mp4 -f mpeg - | v_cam_mic.exe
```

#### 使用ffmpeg实时处理
```bash
ffmpeg -re -i input.mp4 -vf scale=1280:720 -f mpeg - | v_cam_mic.exe
```

#### 从网络流转发
```bash
ffmpeg -i http://example.com/stream.m3u8 -f mpeg - | v_cam_mic.exe
```

#### 调整帧率
```bash
ffmpeg -re -i input.mp4 -r 30 -f mpeg - | v_cam_mic.exe
```

## 编译

```bash
g++ -o v_cam_mic.exe v_cam_mic.cpp queue/share_queue_read.cpp queue/share_queue_write.cpp \
    -I"./ffmpeg/include" -L"./ffmpeg/lib" \
    -lavcodec -lavformat -lavutil -lswscale -lswresample -lwinmm -lstdc++ \
    -static-libgcc -O3
```

## 管道输入说明

当不指定输入参数时，程序会自动从stdin读取：

```bash
# 方式1：直接管道
ffmpeg ... | v_cam_mic.exe

# 方式2：明确指定
echo pipe: | v_cam_mic.exe
```

## 系统要求

- Windows 10/11
- OBS Studio（用于虚拟摄像头）
- FFmpeg（可选，用于管道输入）

## 注意事项

- 确保 OBS Virtual Camera 已安装
- 直接使用视频原始分辨率，可能较高
- 音频使用 WaveOut API 播放
