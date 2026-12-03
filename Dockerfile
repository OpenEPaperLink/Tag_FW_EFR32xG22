# Credit goes to https://github.com/NabuCasa/silabs-firmware-builder
FROM debian:trixie

ARG DEBIAN_FRONTEND=noninteractive

RUN \
    apt-get update \
    && apt-get install -y --no-install-recommends \
       bzip2 \
       curl \
       git \
       git-lfs \
       jq \
       libdbus-1-3 \
       yq \
       libgl1 \
       make \
       openjdk-21-jre-headless \
       libglib2.0-0 \
       patch \
       python3 \
       python3-pip \
       unzip \
       xz-utils

# Install Simplicity Commander from the versioned Simplicity Studio update site
# (the unversioned www.silabs.com download refuses scripted access with a 403),
# checked against a known SHA-256. Extracts to /opt/commander.
ARG COMMANDER_VERSION="1.25.0"
ARG COMMANDER_FILE="Commander_linux_x86_64_1v25p0b1995.tar.bz"
ARG COMMANDER_SHA256="956ae8e9e1600e492e1c4e57d271941ebf83bde6bfe23530a4e09ea300fdea32"
RUN \
    curl -fL -o commander.tar.bz \
       "https://updates.silabs.com/studio/v6/updates/update_site/archives/commander/${COMMANDER_VERSION}/${COMMANDER_FILE}" \
    && echo "${COMMANDER_SHA256}  commander.tar.bz" | sha256sum -c - \
    && tar -C /opt -xjf commander.tar.bz \
    && test -x /opt/commander/commander \
    && rm commander.tar.bz

ENV PATH="$PATH:/opt/commander"

# Install Silicon Labs Configurator (slc) from the versioned Simplicity Studio
# update site, checked against a known SHA-256.
ARG SLC_CLI_VERSION="6.0.22"
ARG SLC_CLI_SHA256="f05e078b369d7e7dbfa31bdd2ad8edf61f04a9291393deab4702137639ba7d19"
RUN \
    curl -fL -o slc_cli_linux.zip \
       "https://updates.silabs.com/studio/v6/updates/update_site/archives/slc-cli/${SLC_CLI_VERSION}/slc-cli.linux.gtk.x86_64.zip" \
    && echo "${SLC_CLI_SHA256}  slc_cli_linux.zip" | sha256sum -c - \
    && unzip -q -d /opt slc_cli_linux.zip \
    && rm slc_cli_linux.zip

# slc 6 no longer bundles its Python adapter pack (slc 5 shipped it under
# developer/adapter_packs/python). Without it the SDK's template generators and
# the radio configurator (rail_config.c) fail. Install it where slc looks for it.
ARG SLC_PYTHON_VERSION="3.10.3"
ARG SLC_PYTHON_SHA256="26f56b1cfa05b2b3b7dafb2c2a5e3c19498389c34dfe68be800f71f476c86363"
RUN \
    curl -fL -o slc_python.zip \
       "https://updates.silabs.com/studio/v6/updates/update_site/archives/python/${SLC_PYTHON_VERSION}/python.${SLC_PYTHON_VERSION}.gtk.linux.x86_64.zip" \
    && echo "${SLC_PYTHON_SHA256}  slc_python.zip" | sha256sum -c - \
    && mkdir -p /opt/slc_cli/bin/slc-cli/developer/adapter_packs \
    && unzip -q -d /opt/slc_cli/bin/slc-cli/developer/adapter_packs slc_python.zip \
    && test -f /opt/slc_cli/bin/slc-cli/developer/adapter_packs/python/apack.json \
    && rm slc_python.zip

ENV PATH="$PATH:/opt/slc_cli"

ARG GCC_ARM_VERSION="12.2.rel1"

# Install ARM GCC embedded toolchain
RUN \
    curl -O https://armkeil.blob.core.windows.net/developer/Files/downloads/gnu/${GCC_ARM_VERSION}/binrel/arm-gnu-toolchain-${GCC_ARM_VERSION}-x86_64-arm-none-eabi.tar.xz \
    && tar -C /opt -xJf arm-gnu-toolchain-${GCC_ARM_VERSION}-x86_64-arm-none-eabi.tar.xz \
    && rm arm-gnu-toolchain-${GCC_ARM_VERSION}-x86_64-arm-none-eabi.tar.xz

ENV PATH="$PATH:/opt/arm-gnu-toolchain-${GCC_ARM_VERSION}-x86_64-arm-none-eabi/bin"

ARG GECKO_SDK_VERSION="v4.4.1"

RUN \
    git clone --depth 1 -b ${GECKO_SDK_VERSION} \
       https://github.com/SiliconLabs/gecko_sdk.git \
    && rm -rf gecko_sdk/.git

ARG USERNAME=builder
ARG USER_UID=1000
ARG USER_GID=$USER_UID

# Create the user
RUN groupadd --gid $USER_GID $USERNAME \
    && useradd --uid $USER_UID --gid $USER_GID -m $USERNAME

USER $USERNAME
WORKDIR /build

RUN \
    slc configuration \
           --sdk="/gecko_sdk/" \
    && slc signature trust --sdk "/gecko_sdk/" \
    && slc configuration \
           --gcc-toolchain="/opt/arm-gnu-toolchain-${GCC_ARM_VERSION}-x86_64-arm-none-eabi/"

RUN python3 -m pip install bincopy --break-system-packages
