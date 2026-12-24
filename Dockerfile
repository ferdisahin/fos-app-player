# Debian 13 for arm64, the same libraries as FOS TV: docker build --platform linux/arm64 -t fos-player-build .
FROM debian:trixie-slim
RUN printf 'APT::Install-Recommends "0";\nAcquire::Languages "none";\n' > /etc/apt/apt.conf.d/90fos \
 && apt-get update && apt-get install -y gcc libc6-dev make pkg-config python3 \
    libavformat-dev libavcodec-dev libavutil-dev libswresample-dev libdvdread-dev libdvdnav-dev libbluray-dev libudfread-dev libcdio-dev \
    ffmpeg dvdauthor genisoimage udftools && apt-get clean
