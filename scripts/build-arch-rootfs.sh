#!/usr/bin/env bash
set -Eeuo pipefail

# Build standalone persistent Arch Linux ARM (aarch64) + On-Demand GPU-Accelerated KDE Plasma 6 Wayland
# rootfs for OnePlus 7T (HD1901 / hotdogb) -> sparse ext4 image ready for `fastboot flash userdata`
# (auto-expanded on first boot via hotdogb-firstboot.service to fill all 95.7 GiB of /dev/sda22!).

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
BUILD_HOME="${BUILD_HOME:-/home/ivana}"
KERNEL_SRC="${KERNEL_SRC:-$BUILD_HOME/hotdogb-mainline/linux-7.0}"
KERNEL_OUT="${KERNEL_OUT:-$BUILD_HOME/hotdogb-mainline/build-7.0}"
WORK="${WORK:-$BUILD_HOME/hotdogb-mainline/arch-build}"
MIGRATE_DIR="${MIGRATE_DIR:-$BUILD_HOME/hotdogb-mainline/arch-migrate}"
ROOTFS="$WORK/rootfs"
RAW_EXT4="$WORK/hotdogb-arch-rootfs.ext4"
ARCH_TAR="${ARCH_TAR:-$WORK/ArchLinuxARM-aarch64-latest.tar.gz}"
RELEASE_OUT="${RELEASE_OUT:-$REPO_DIR/out}"
DEV_USER="${DEV_USER:-onevps}"
DEV_PASS="${DEV_PASS:-onevps}"
ENABLE_NODECTL="${ENABLE_NODECTL:-1}" # 1 = Qt6 OLED touch UI (nodectl-ui), 0 = classic tmux OLED console
NODECTL_BIN="${NODECTL_BIN:-}"        # Optional prebuilt aarch64 nodectl binary path
IMG_SIZE_MB="${IMG_SIZE_MB:-6144}"  # 6 GiB image -> auto-expands to 95.7 GiB on first boot!

if [ "$(id -u)" -ne 0 ]; then
    echo "Must run as root to preserve ownership and mount chroot." >&2
    exit 1
fi

mkdir -p "$WORK" "$RELEASE_OUT"

echo "=== [1/8] Ensuring QEMU binfmt_misc & Arch Linux ARM tarball ==="
if [ ! -e /proc/sys/fs/binfmt_misc/qemu-aarch64 ]; then
    mount -t binfmt_misc binfmt_misc /proc/sys/fs/binfmt_misc 2>/dev/null || true
    update-binfmts --enable qemu-aarch64 2>/dev/null || true
    if [ ! -e /proc/sys/fs/binfmt_misc/qemu-aarch64 ]; then
        echo ':qemu-aarch64:M::\x7fELF\x02\x01\x01\x00\x00\x00\x00\x00\x00\x00\x00\x00\x02\x00\xb7\x00:\xff\xff\xff\xff\xff\xff\xff\x00\xff\xff\xff\xff\xff\xff\xff\xff\xfe\xff\xff\xff:/usr/bin/qemu-aarch64-static:OCF' > /proc/sys/fs/binfmt_misc/register
    fi
fi

if [ ! -s "$ARCH_TAR" ]; then
    curl -fsSL --retry 3 "http://os.archlinuxarm.org/os/ArchLinuxARM-aarch64-latest.tar.gz.md5" -o "${ARCH_TAR}.md5"
    curl -fL --retry 3 "http://os.archlinuxarm.org/os/ArchLinuxARM-aarch64-latest.tar.gz" -o "${ARCH_TAR}.tmp"
    mv -f "${ARCH_TAR}.tmp" "$ARCH_TAR"
fi
if [ -s "${ARCH_TAR}.md5" ]; then
    (cd "$(dirname "$ARCH_TAR")" && md5sum -c "$(basename "$ARCH_TAR").md5")
fi

echo "=== [2/8] Extracting fresh Arch Linux ARM rootfs ==="
umount -lf "$ROOTFS/dev/pts" "$ROOTFS/dev" "$ROOTFS/proc" "$ROOTFS/sys" 2>/dev/null || true
rm -rf "$ROOTFS"
mkdir -p "$ROOTFS"
bsdtar -xpf "$ARCH_TAR" -C "$ROOTFS"

# Configure pacman for QEMU chroot & non-Landlock mainline kernels
if ! grep -q '^DisableSandbox' "$ROOTFS/etc/pacman.conf"; then
    sed -i 's/^#DisableSandbox/DisableSandbox/' "$ROOTFS/etc/pacman.conf"
    grep -q '^DisableSandbox' "$ROOTFS/etc/pacman.conf" || sed -i '/^\[options\]/a DisableSandbox' "$ROOTFS/etc/pacman.conf"
fi
sed -i 's/^CheckSpace/#CheckSpace/' "$ROOTFS/etc/pacman.conf"
sed -i 's/^#ParallelDownloads/ParallelDownloads/' "$ROOTFS/etc/pacman.conf"
sed -i 's/^#Color/Color/' "$ROOTFS/etc/pacman.conf"

rm -f "$ROOTFS/etc/resolv.conf"
cp /etc/resolv.conf "$ROOTFS/etc/resolv.conf"
cp /usr/bin/qemu-aarch64-static "$ROOTFS/usr/bin/"

mount --bind "$ROOTFS" "$ROOTFS"
mount --bind /dev "$ROOTFS/dev"
mount --bind /dev/pts "$ROOTFS/dev/pts"
mount -t proc proc "$ROOTFS/proc"
mount -t sysfs sys "$ROOTFS/sys"
cleanup() {
    umount -lf "$ROOTFS/dev/pts" "$ROOTFS/dev" "$ROOTFS/proc" "$ROOTFS/sys" "$ROOTFS" 2>/dev/null || true
}
trap cleanup EXIT

echo "=== [3/8] Upgrading Arch Linux ARM & installing VPS, Dev, Agent, and KDE Plasma 6 Wayland packages ==="
chroot "$ROOTFS" /bin/bash -Eeuo pipefail -c '
pacman-key --init
pacman-key --populate archlinuxarm
# Remove distro kernel & bloat desktop GPU firmwares (we boot mainline Linux 7.0 + verified HD1901 firmware!)
pacman -Rdd --noconfirm linux-aarch64 linux-firmware linux-firmware-amdgpu linux-firmware-nvidia linux-firmware-intel linux-firmware-radeon linux-firmware-broadcom linux-firmware-mediatek linux-firmware-marvell linux-firmware-mellanox linux-firmware-qlogic linux-firmware-nfp linux-firmware-liquidio linux-firmware-netronome linux-firmware-other linux-firmware-cirrus linux-firmware-ti linux-firmware-realtek linux-firmware-atheros 2>/dev/null || true

pacman -Syu --noconfirm

# Core VPS, Networking, Bluetooth, Dev, Agent Hosting, and On-Demand KDE Plasma 6 Wayland
pacman -S --noconfirm --needed \
    base-devel git meson ninja pkgconf cmake \
    sudo openssh kbd e2fsprogs iproute2 iw wpa_supplicant networkmanager dnsmasq nftables \
    bluez bluez-utils zram-generator \
    docker docker-compose \
    python python-pip nodejs npm \
    tmux htop btop fastfetch curl wget jq vim nano rsync usbutils pciutils \
    polkit upower \
    alsa-utils alsa-ucm-conf pipewire pipewire-pulse wireplumber \
    mesa vulkan-freedreno vulkan-tools mesa-utils xorg-xwayland \
    plasma-desktop kwin kscreen konsole dolphin \
    plasma-nm plasma-pa bluedevil powerdevil xdg-desktop-portal-kde \
    breeze breeze-gtk breeze-icons \
    ttf-dejavu noto-fonts wl-clipboard firefox
'

echo "=== [4/8] Building Qualcomm hardware daemons (qrtr, rmtfs, tqftpserv, qbootctl) natively for glibc aarch64 ==="
chroot "$ROOTFS" /bin/bash -Eeuo pipefail -c '
export GIT_TERMINAL_PROMPT=0
mkdir -p /tmp/qcom-build
cd /tmp/qcom-build

echo "--- Building qrtr ---"
rm -rf qrtr
git clone --depth 1 https://github.com/linux-msm/qrtr.git
gcc -O2 -Wall -fPIC -shared -Iqrtr/include -Iqrtr/lib -o /usr/lib/libqrtr.so.1.2 qrtr/lib/logging.c qrtr/lib/qrtr.c qrtr/lib/qmi.c
ln -sf libqrtr.so.1.2 /usr/lib/libqrtr.so.1
ln -sf libqrtr.so.1 /usr/lib/libqrtr.so
cp qrtr/include/libqrtr.h /usr/include/
gcc -O2 -Wall -Iqrtr/include -Iqrtr/lib -o /usr/bin/qrtr-lookup qrtr/src/lookup.c -lqrtr
gcc -O2 -Wall -Iqrtr/include -Iqrtr/lib -o /usr/bin/qrtr-cfg qrtr/src/cfg.c qrtr/src/addr.c -lqrtr
ldconfig

echo "--- Building rmtfs ---"
rm -rf rmtfs
git clone --depth 1 https://github.com/linux-msm/rmtfs.git
make -C rmtfs prefix=/usr -j 1
make -C rmtfs prefix=/usr install

echo "--- Building tqftpserv ---"
rm -rf tqftpserv
git clone --depth 1 https://github.com/linux-msm/tqftpserv.git
gcc -O2 -Wall -o /usr/bin/tqftpserv tqftpserv/tqftpserv.c tqftpserv/translate.c -lqrtr -lzstd

echo "--- Building qbootctl (with slot-B active GUID swap fix for linux-msm/qbootctl#4) ---"
rm -rf qbootctl
git clone --depth 1 https://github.com/linux-msm/qbootctl.git
python3 - << 'PY'
p = 'qbootctl/bootctrl_impl.c'
s = open(p).read()
old = """\t\tmemcpy(pentryA->type, active_guid, sizeof(pentryA->type));
\t\tmemcpy(pentryB->type, inactive_guid, sizeof(pentryB->type));"""
new = """\t\tif (slot == 0) {
\t\t\tmemcpy(pentryA->type, active_guid, sizeof(pentryA->type));
\t\t\tmemcpy(pentryB->type, inactive_guid, sizeof(pentryB->type));
\t\t} else {
\t\t\tmemcpy(pentryA->type, inactive_guid, sizeof(pentryA->type));
\t\t\tmemcpy(pentryB->type, active_guid, sizeof(pentryB->type));
\t\t}"""
if old in s:
    s = s.replace(old, new, 1)
    open(p, 'w').write(s)
PY
gcc -O2 -Wall -Iqbootctl -o /usr/bin/qbootctl qbootctl/bootctrl_impl.c qbootctl/crc32.c qbootctl/gpt-utils.c qbootctl/qbootctl.c qbootctl/ufs-bsg.c

rm -rf /tmp/qcom-build
which qrtr-lookup rmtfs tqftpserv qbootctl
'

echo "=== [5/8] Installing Linux 7.0.0-hotdogb-vps kernel modules & HD1901 firmware ==="
make -C "$KERNEL_SRC" ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- \
    O="$KERNEL_OUT" INSTALL_MOD_PATH="$ROOTFS" INSTALL_MOD_STRIP=1 modules_install

mkdir -p "$ROOTFS/usr/lib/firmware"
if [ -d "$MIGRATE_DIR/lib/firmware" ]; then
    cp -a "$MIGRATE_DIR/lib/firmware/." "$ROOTFS/usr/lib/firmware/"
    echo "Copied verified HD1901 firmware (modem, cdsp, adsp, venus, adreno, WCN3990 board-2.bin, QCA BT)"
fi

# Install OnePlus 7T ALSA UCM2 profile (Built-in Stereo Speakers on MultiMedia1 / QUAT_MI2S_RX)
if [ -d "$REPO_DIR/rootfs-overlay/usr/share/alsa/ucm2/Qualcomm/sm8250" ]; then
    mkdir -p "$ROOTFS/usr/share/alsa/ucm2/Qualcomm/sm8250" "$ROOTFS/usr/share/alsa/ucm2/conf.d/sm8250"
    cp -a "$REPO_DIR/rootfs-overlay/usr/share/alsa/ucm2/Qualcomm/sm8250/OnePlus-7T"*.conf \
        "$ROOTFS/usr/share/alsa/ucm2/Qualcomm/sm8250/"
    ln -sf ../../Qualcomm/sm8250/OnePlus-7T.conf \
        "$ROOTFS/usr/share/alsa/ucm2/conf.d/sm8250/OnePlus 7T.conf"
fi

# Pin PipeWire/WirePlumber QDSP6 format to S16LE 48 kHz (S24_LE on q6asm-dai outputs silence)
if [ -f "$REPO_DIR/rootfs-overlay/etc/wireplumber/wireplumber.conf.d/51-qcom-hotdogb.conf" ]; then
    mkdir -p "$ROOTFS/etc/wireplumber/wireplumber.conf.d"
    install -m 644 "$REPO_DIR/rootfs-overlay/etc/wireplumber/wireplumber.conf.d/51-qcom-hotdogb.conf" \
        "$ROOTFS/etc/wireplumber/wireplumber.conf.d/51-qcom-hotdogb.conf"
fi

# Pin deterministic Wi-Fi MAC and disable Wi-Fi power_save (prevents IP drift and 24/7 VPS disassoc)
mkdir -p "$ROOTFS/etc/NetworkManager/conf.d"
cat > "$ROOTFS/etc/NetworkManager/conf.d/30-hotdogb-wifi.conf" <<'EOF'
[connection-hotdogb-wifi]
match-device=type:wifi
wifi.cloned-mac-address=stable
wifi.powersave=2
EOF

echo "=== [6/8] Configuring hostname, locale, user ($DEV_USER), SSH, Wi-Fi, Bluetooth, and modprobe ==="
echo "hotdogb-vps" > "$ROOTFS/etc/hostname"
cat > "$ROOTFS/etc/hosts" <<'EOF'
127.0.0.1   localhost
::1         localhost
127.0.1.1   hotdogb-vps.localdomain hotdogb-vps
EOF

sed -i 's/^#en_US.UTF-8 UTF-8/en_US.UTF-8 UTF-8/' "$ROOTFS/etc/locale.gen"
echo "LANG=en_US.UTF-8" > "$ROOTFS/etc/locale.conf"
ln -sf /usr/share/zoneinfo/UTC "$ROOTFS/etc/localtime"
chroot "$ROOTFS" locale-gen

# Preserve /etc/machine-id so WCN3990 BD_ADDR stays identical & Bluetooth pairings migrate seamlessly!
if [ -s "$MIGRATE_DIR/etc/machine-id" ]; then
    cp "$MIGRATE_DIR/etc/machine-id" "$ROOTFS/etc/machine-id"
    chmod 444 "$ROOTFS/etc/machine-id"
fi

# Create DEV_USER with sudo + hardware groups; remove default alarm user
chroot "$ROOTFS" /bin/bash -Eeuo pipefail -c "
userdel -r alarm 2>/dev/null || true
groupadd -f docker
groupadd -f input
groupadd -f render
groupadd -f video
useradd -m -G wheel,video,render,input,audio,docker,uucp -s /bin/bash '$DEV_USER'
echo '$DEV_USER:$DEV_PASS' | chpasswd
passwd -l root
"
mkdir -p "$ROOTFS/etc/sudoers.d"
echo "%wheel ALL=(ALL:ALL) NOPASSWD: ALL" > "$ROOTFS/etc/sudoers.d/10-wheel"
chmod 440 "$ROOTFS/etc/sudoers.d/10-wheel"

# SSH key-only authentication for both root and DEV_USER
mkdir -p "$ROOTFS/etc/ssh/sshd_config.d"
cat > "$ROOTFS/etc/ssh/sshd_config.d/10-hotdogb.conf" <<'EOF'
PermitRootLogin prohibit-password
PasswordAuthentication no
KbdInteractiveAuthentication no
PubkeyAuthentication yes
EOF

if [ -s "$MIGRATE_DIR/root/.ssh/authorized_keys" ]; then
    mkdir -p "$ROOTFS/root/.ssh" "$ROOTFS/home/$DEV_USER/.ssh"
    cp "$MIGRATE_DIR/root/.ssh/authorized_keys" "$ROOTFS/root/.ssh/authorized_keys"
    cp "$MIGRATE_DIR/root/.ssh/authorized_keys" "$ROOTFS/home/$DEV_USER/.ssh/authorized_keys"
    chmod 700 "$ROOTFS/root/.ssh" "$ROOTFS/home/$DEV_USER/.ssh"
    chmod 600 "$ROOTFS/root/.ssh/authorized_keys" "$ROOTFS/home/$DEV_USER/.ssh/authorized_keys"
    chroot "$ROOTFS" chown -R "$DEV_USER:$DEV_USER" "/home/$DEV_USER/.ssh"
fi

# Migrate Bluetooth pairings (Keychron V1 Max + Razer Orochi V2)
if [ -d "$MIGRATE_DIR/var/lib/bluetooth" ]; then
    mkdir -p "$ROOTFS/var/lib/bluetooth"
    cp -a "$MIGRATE_DIR/var/lib/bluetooth/." "$ROOTFS/var/lib/bluetooth/"
    chmod 700 "$ROOTFS/var/lib/bluetooth"
fi

# NetworkManager: never touch usb0 (172.16.42.1) or Docker bridges; migrate Wi-Fi profile
mkdir -p "$ROOTFS/etc/NetworkManager/conf.d" "$ROOTFS/etc/NetworkManager/system-connections"
cat > "$ROOTFS/etc/NetworkManager/conf.d/10-hotdogb-unmanaged.conf" <<'EOF'
[keyfile]
unmanaged-devices=interface-name:usb0;interface-name:docker0;interface-name:veth*;interface-name:br-*
EOF

if [ -r "$MIGRATE_DIR/etc/wpa_supplicant/wpa_supplicant.conf" ]; then
    python3 - "$MIGRATE_DIR/etc/wpa_supplicant/wpa_supplicant.conf" "$ROOTFS/etc/NetworkManager/system-connections/hotdogb-wifi.nmconnection" <<'PYWIFI'
import re, sys, uuid
src, dst = sys.argv[1], sys.argv[2]
txt = open(src, "r", encoding="utf-8", errors="ignore").read()
m_ssid = re.search(r'ssid="([^"]+)"', txt)
m_psk_q = re.search(r'psk="([^"]+)"', txt)
m_psk_h = re.search(r'psk=([0-9a-fA-F]{64})', txt)
if m_ssid and (m_psk_q or m_psk_h):
    ssid = m_ssid.group(1)
    psk = m_psk_q.group(1) if m_psk_q else m_psk_h.group(1)
    with open(dst, "w", encoding="utf-8") as f:
        f.write(f"""[connection]
id={ssid}
uuid={uuid.uuid4()}
type=wifi
autoconnect=true

[wifi]
mode=infrastructure
ssid={ssid}

[wifi-security]
key-mgmt=wpa-psk
psk={psk}

[ipv4]
method=auto

[ipv6]
method=auto
""")
    print(f"Migrated Wi-Fi SSID '{ssid}' into NetworkManager profile")
PYWIFI
    chmod 600 "$ROOTFS/etc/NetworkManager/system-connections/hotdogb-wifi.nmconnection" 2>/dev/null || true
fi

# dnsmasq: DHCP only on usb0 (172.16.42.1/24), DNS disabled (port=0)
mkdir -p "$ROOTFS/etc/dnsmasq.d"
cat > "$ROOTFS/etc/dnsmasq.conf" <<'EOF'
conf-dir=/etc/dnsmasq.d/,*.conf
EOF
cat > "$ROOTFS/etc/dnsmasq.d/usb0.conf" <<'EOF'
interface=usb0
bind-interfaces
dhcp-range=172.16.42.2,172.16.42.200,255.255.255.0,1h
dhcp-option=3
dhcp-option=6
port=0
EOF

# Prevent early ADSP/modem/Wi-Fi race: enforce qrtr_smd + qcom_pd_mapper before qcom_q6v5_pas via softdep
mkdir -p "$ROOTFS/etc/modprobe.d" "$ROOTFS/etc/modules-load.d"
cat > "$ROOTFS/etc/modprobe.d/hotdogb.conf" <<'EOF'
softdep qcom_q6v5_pas pre: qrtr qrtr_smd qcom_pd_mapper
blacklist qcom_q6v5_mss
blacklist ath10k_snoc
blacklist typec_displayport
EOF
cat > "$ROOTFS/etc/modules-load.d/hotdogb.conf" <<'EOF'
qrtr
qrtr_smd
qcom_pd_mapper
qcom_q6v5_pas
dispcc-sm8250
qcom_refgen_regulator
panel-samsung-sofef03f
msm
hci_uart
btqca
bluetooth
hidp
hid_generic
usbhid
uhid
fastrpc
venus_core
venus_dec
venus_enc
apr
q6afe
q6asm
snd-soc-tfa9872
snd-soc-hdmi-codec
snd-soc-sm8250
snd-usb-audio
EOF

# 2 GiB ZRAM swap via systemd zram-generator
cat > "$ROOTFS/etc/systemd/zram-generator.conf" <<'EOF'
[zram0]
zram-size = 2048
compression-algorithm = zstd
swap-priority = 100
EOF

# Basic fstab
cat > "$ROOTFS/etc/fstab" <<'EOF'
/dev/sda22  /  ext4  rw,noatime,errors=remount-ro  0  1
EOF

echo "=== [7/8] Installing OnePlus 7T scripts, OLED dashboard, Plasma 6 DP handler & systemd units ==="
mkdir -p "$ROOTFS/usr/local/bin"
for f in hotdogb-charge-guard.sh hotdogb-thermal-cap.sh hotdogb-bt-init.sh hotdogb-console.sh hotdogb-stats-screen.sh hotdogb-touch-ctrl.py hotdogb-dash hotdogb-prepare-board.py; do
    sed 's/\r$//' "$REPO_DIR/rootfs-overlay/usr/local/bin/$f" > "$ROOTFS/usr/local/bin/$f"
    chmod 755 "$ROOTFS/usr/local/bin/$f"
done

# Default /etc/hotdogb-dash.conf (Arch uses Plasma 6 Wayland on-demand when docked)
cat > "$ROOTFS/etc/hotdogb-dash.conf" <<'EOF'
DASH_TITLE="OnePlus 7T (hotdogb) - Arch Linux ARM / 7.0"
DASH_MODE="split"
TERM_AUTOLOGIN=0
KEEP_AWAKE_ON_DP=1
DP_SESSION="plasma"
DP_OLED_MODE="blank"
REFRESH_SEC=3
IDLE_SLEEP_SEC=60
CUSTOM_SCRIPT=""
EOF

# Helper: hotdogb-firstboot.sh (auto-expands /dev/sda22 to 95.7 GiB on first boot)
cat > "$ROOTFS/usr/local/bin/hotdogb-firstboot.sh" <<'EOF'
#!/bin/sh
set -u
if [ ! -f /var/lib/hotdogb-resized ]; then
    ROOT_DEV=$(findmnt -no SOURCE / 2>/dev/null || echo /dev/sda22)
    if [ -b "$ROOT_DEV" ]; then
        resize2fs "$ROOT_DEV" >/var/log/hotdogb-firstboot.log 2>&1 && touch /var/lib/hotdogb-resized || true
    fi
fi
EOF
chmod 755 "$ROOTFS/usr/local/bin/hotdogb-firstboot.sh"

# Helper: hotdogb-usb-gadget.sh (composite USB NCM 172.16.42.1 + ACM ttyGS0)
cat > "$ROOTFS/usr/local/bin/hotdogb-usb-gadget.sh" <<'EOF'
#!/bin/sh
set -u
mountpoint -q /sys/kernel/config || mount -t configfs none /sys/kernel/config 2>/dev/null || true
G=/sys/kernel/config/usb_gadget/g1
if [ ! -d "$G" ]; then
    mkdir -p "$G"
    echo 0x1d6b > "$G/idVendor"
    echo 0x0104 > "$G/idProduct"
    echo 0x0200 > "$G/bcdUSB"
    echo 0x0700 > "$G/bcdDevice"
    echo 0xEF > "$G/bDeviceClass"
    echo 0x02 > "$G/bDeviceSubClass"
    echo 0x01 > "$G/bDeviceProtocol"
    mkdir -p "$G/strings/0x409"
    echo "hotdogb-7.0" > "$G/strings/0x409/serialnumber"
    echo "OnePlus7T-Linux" > "$G/strings/0x409/manufacturer"
    echo "hotdogb Arch VPS" > "$G/strings/0x409/product"
    mkdir -p "$G/configs/c.1/strings/0x409"
    echo "NCM+ACM" > "$G/configs/c.1/strings/0x409/configuration"
    echo 500 > "$G/configs/c.1/MaxPower"
    mkdir -p "$G/functions/ncm.usb0"
    echo "02:00:74:68:01:01" > "$G/functions/ncm.usb0/host_addr" 2>/dev/null || true
    echo "02:00:74:68:01:02" > "$G/functions/ncm.usb0/dev_addr" 2>/dev/null || true
    mkdir -p "$G/functions/acm.GS0"
    ln -sf "$G/functions/ncm.usb0" "$G/configs/c.1/"
    ln -sf "$G/functions/acm.GS0" "$G/configs/c.1/"
fi
# Unbind peripheral UDC if USB-C is in Host mode (e.g. DisplayPort monitor / USB hub attached)
if grep -q '\[host\]' /sys/class/typec/port0/data_role 2>/dev/null; then
    if [ -n "$(cat "$G/UDC" 2>/dev/null)" ]; then
        echo "" > "$G/UDC" 2>/dev/null || true
    fi
    ip link set lo up 2>/dev/null || true
    exit 0
fi
UDC=""
for i in 1 2 3 4 5; do
    UDC=$(ls /sys/class/udc 2>/dev/null | head -n 1 || true)
    [ -n "$UDC" ] && break
    sleep 1
done
if [ -n "$UDC" ] && [ -z "$(cat "$G/UDC" 2>/dev/null)" ]; then
    echo "$UDC" > "$G/UDC" || true
    sleep 1
fi
ip link set lo up 2>/dev/null || true
if ip link show usb0 >/dev/null 2>&1; then
    ip addr replace 172.16.42.1/24 dev usb0 2>/dev/null || true
    ip link set usb0 up 2>/dev/null || true
    systemctl start --no-block dnsmasq.service 2>/dev/null || true
fi
EOF
chmod 755 "$ROOTFS/usr/local/bin/hotdogb-usb-gadget.sh"

# Helper: hotdogb-wifi-bringup.sh (waits for rmtfs-booted modem -> ath10k_snoc)
cat > "$ROOTFS/usr/local/bin/hotdogb-wifi-bringup.sh" <<'EOF'
#!/bin/sh
set -u
for i in $(seq 1 40); do
    grep -qx running /sys/class/remoteproc/remoteproc0/state 2>/dev/null && break
    sleep 0.25
done
sleep 1
modprobe ath10k_snoc 2>/dev/null || true
sleep 2
exit 0
EOF
chmod 755 "$ROOTFS/usr/local/bin/hotdogb-wifi-bringup.sh"

# Helper: hotdogb-watchdog.sh (keeps APSS /dev/watchdog fed and cleanly magic-closes with 'V' on shutdown)
cat > "$ROOTFS/usr/local/bin/hotdogb-watchdog.sh" <<'EOF'
#!/bin/sh
[ -c /dev/watchdog ] || exit 0
exec 3>/dev/watchdog
cleanup() {
    printf 'V' >&3 2>/dev/null || true
    exec 3>&- 2>/dev/null || true
    exit 0
}
trap cleanup TERM INT HUP
while true; do
    printf '1' >&3 2>/dev/null || exit 1
    sleep 10 &
    wait $! || true
done
EOF
chmod 755 "$ROOTFS/usr/local/bin/hotdogb-watchdog.sh"

# Helper: hotdogb-qbootctl.sh (health-gated Android A/B slot commit)
cat > "$ROOTFS/usr/local/bin/hotdogb-qbootctl.sh" <<'EOF'
#!/bin/sh
set -u
command -v qbootctl >/dev/null 2>&1 || exit 0
for i in 1 2 3 4 5 6 7 8 9 10; do
    if systemctl is-active --quiet sshd.service; then
        qbootctl -m >/dev/null 2>&1 || true
        exit 0
    fi
    sleep 1
done
exit 0
EOF
chmod 755 "$ROOTFS/usr/local/bin/hotdogb-qbootctl.sh"

# Helper: hotdogb-kscreen-init.sh (auto-selects <=65Hz 2-lane HBR2 mode on DP-1 & disables DSI-1 in Plasma 6)
cat > "$ROOTFS/usr/local/bin/hotdogb-kscreen-init.sh" <<'EOF'
#!/bin/sh
command -v kscreen-doctor >/dev/null 2>&1 || exit 0
OUT_INFO=""
for i in 1 2 3 4 5 6 7 8; do
    OUT_INFO=$(kscreen-doctor -o 2>/dev/null | sed 's/\x1b\[[0-9;]*m//g')
    printf '%s\n' "$OUT_INFO" | grep -qE '^Output:.*(DP|HDMI)-' && break
    sleep 1
done
EXT_OUT=$(printf '%s\n' "$OUT_INFO" | awk '/^Output:/ && $3 ~ /^(DP|HDMI)-/ { print $3; exit }')
[ -n "$EXT_OUT" ] || exit 0

# Pick highest-area mode with refresh rate 48..65 Hz (2-lane HBR2 safe at 24 bpp)
BEST_ID=$(printf '%s\n' "$OUT_INFO" | awk -v out="$EXT_OUT" '
    /^Output:/ { in_out = ($3 == out); next }
    in_out && /Modes:/ {
        for (i = 1; i <= NF; i++) {
            tok = $i
            gsub(/[*!]/, "", tok)
            if (tok ~ /^[0-9]+:[0-9]+x[0-9]+@[0-9]+(\.[0-9]+)?$/) {
                split(tok, a, ":")
                split(a[2], b, "@")
                split(b[1], wh, "x")
                area = wh[1] * wh[2]
                rate = b[2] + 0
                if (rate >= 48 && rate <= 65) {
                    if (area > best_area || (area == best_area && rate > best_rate)) {
                        best_area = area
                        best_rate = rate
                        best_id = a[1]
                    }
                }
            }
        }
    }
    END { if (best_id != "") print best_id }
')

if [ -n "$BEST_ID" ]; then
    kscreen-doctor "output.DSI-1.disable" "output.${EXT_OUT}.enable" "output.${EXT_OUT}.mode.${BEST_ID}" "output.${EXT_OUT}.position.0,0" "output.${EXT_OUT}.priority.1" >/dev/null 2>&1 || true
else
    kscreen-doctor "output.DSI-1.disable" "output.${EXT_OUT}.enable" "output.${EXT_OUT}.position.0,0" "output.${EXT_OUT}.priority.1" >/dev/null 2>&1 || true
fi
EOF
chmod 755 "$ROOTFS/usr/local/bin/hotdogb-kscreen-init.sh"

# Plasma 6 autostart entry for DEV_USER (runs kscreen-doctor on docked login)
mkdir -p "$ROOTFS/home/$DEV_USER/.config/autostart"
cat > "$ROOTFS/home/$DEV_USER/.config/autostart/hotdogb-kscreen.desktop" <<'EOF'
[Desktop Entry]
Type=Application
Name=Hotdogb DP Display Mode Setup
Exec=/usr/local/bin/hotdogb-kscreen-init.sh
OnlyShowIn=KDE;
X-KDE-Autostart-Phase=1
EOF

# Disable KDE screen locking / DPMS auto-sleep on docked external monitor by default
cat > "$ROOTFS/home/$DEV_USER/.config/kscreenlockerrc" <<'EOF'
[Daemon]
Autolock=false
LockOnResume=false
EOF
cat > "$ROOTFS/home/$DEV_USER/.config/powerdevilrc" <<'EOF'
[AC][Display]
DimDisplayWhenIdle=false
TurnOffDisplayWhenIdle=false

[Battery][Display]
DimDisplayWhenIdle=false
TurnOffDisplayWhenIdle=false
EOF
chroot "$ROOTFS" chown -R "$DEV_USER:$DEV_USER" "/home/$DEV_USER/.config"

# On-demand systemd DP session controller (starts/stops hotdogb-dp-session.service on DP hotplug)
cat > "$ROOTFS/usr/local/bin/hotdogb-dp-session.sh" <<'EOF'
#!/bin/sh
# OnePlus 7T (hotdogb) On-Demand External DP/HDMI Desktop Controller (systemd edition)
# Standalone: 0 desktop processes, 0 MB Plasma RAM, OLED dashboard on VT1.
# Docked:     Starts hotdogb-dp-session.service (GPU-accelerated KDE Plasma 6 Wayland on Adreno 640).
# Unplugged:  Stops hotdogb-dp-session.service (100% RAM freed via systemd cgroup v2) & restores OLED!
set -u

CONF_FILE="/etc/hotdogb-dash.conf"
OLED_BL_SAVE="/run/hotdogb-dp-oled-bl.saved"
LOG_FILE="/var/log/hotdogb-dp-session.log"

DP_SESSION="plasma"
DP_OLED_MODE="blank"
if [ -r "$CONF_FILE" ]; then
    while IFS='=' read -r k v; do
        case "$k" in ''|'#'*) continue ;; esac
        v="${v#\"}"; v="${v%\"}"; v="${v#\'}"; v="${v%\'}"
        case "$k" in
            DP_SESSION)   case "$v" in plasma|xfce|none) DP_SESSION="$v" ;; esac ;;
            DP_OLED_MODE) case "$v" in blank|dash) DP_OLED_MODE="$v" ;; esac ;;
        esac
    done < "$CONF_FILE"
fi

log() {
    logger -t hotdogb-dp-session "$*" 2>/dev/null || true
    printf '[%s] %s\n' "$(date '+%F %T')" "$*" >> "$LOG_FILE" 2>/dev/null || true
}

dp_is_connected() {
    for f in /sys/class/drm/card*-DP-*/status; do
        if [ -r "$f" ]; then
            read -r st < "$f" 2>/dev/null || st=""
            [ "$st" = "connected" ] && return 0
        fi
    done
    return 1
}

find_oled_bl() {
    for b in /sys/class/backlight/*/brightness; do
        [ -w "$b" ] && { echo "$b"; return 0; }
    done
    return 1
}

stop_user_plasma() {
    timeout 3 runuser -u onevps -- env \
        XDG_RUNTIME_DIR=/run/user/1000 \
        DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/1000/bus \
        systemctl --user stop --no-block \
        graphical-session.target plasma-workspace.target plasma-workspace-wayland.target \
        plasma-core.target plasma-kwin_wayland.service plasma-plasmashell.service 2>/dev/null || true
    for _i in 1 2 3 4; do
        pgrep -u onevps -x kwin_wayland >/dev/null 2>&1 || break
        sleep 0.5
    done
    pkill -9 -u onevps -x kwin_wayland 2>/dev/null || true
    pkill -9 -u onevps -x kwin_wayland_wrapper 2>/dev/null || true
    pkill -9 -u onevps -x plasmashell 2>/dev/null || true
    sleep 0.5
    timeout 3 runuser -u onevps -- env \
        XDG_RUNTIME_DIR=/run/user/1000 \
        DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/1000/bus \
        systemctl --user reset-failed 2>/dev/null || true
}

pre_dock() {
    log "Preparing dock (DP_SESSION=$DP_SESSION, OLED=$DP_OLED_MODE)..."
    if pgrep -u onevps -x kwin_wayland >/dev/null 2>&1; then stop_user_plasma; fi
    # Stop whichever OLED UI owns /dev/dri/card0 or VT1 before KWin takes DRM master
    if systemctl is-active --quiet nodectl-ui.service 2>/dev/null; then
        systemctl stop nodectl-ui.service 2>/dev/null || true
        for _i in 1 2 3 4 5 6; do
            pgrep -x nodectl >/dev/null 2>&1 || break
            sleep 0.25
        done
    fi
    systemctl stop --no-block hotdogb-stats-screen.service 2>/dev/null || true
    if [ -w /sys/class/vtconsole/vtcon1/bind ]; then
        echo 0 > /sys/class/vtconsole/vtcon1/bind 2>/dev/null || true
    fi
    if [ "$DP_OLED_MODE" = "blank" ]; then
        bl=$(find_oled_bl || true)
        if [ -n "$bl" ]; then
            read -r cur < "$bl" 2>/dev/null || cur="200"
            [ -n "$cur" ] && [ "$cur" != "0" ] && echo "$cur" > "$OLED_BL_SAVE"
            echo 0 > "$bl" 2>/dev/null || true
        fi
    fi
    chvt 7 2>/dev/null || true
}

post_undock() {
    stop_user_plasma
    log "Restoring standalone OLED VPS after undock..."
    # Guarantee VT7 is unlocked back to VT_AUTO + KD_TEXT before switching to VT1
    python3 -c 'import fcntl,os,struct
try:
 fd=os.open("/dev/tty7",os.O_RDWR)
 fcntl.ioctl(fd,0x5602,struct.pack("BBhhh",0,0,0,0,0))
 fcntl.ioctl(fd,0x4B3A,0)
 os.close(fd)
except Exception: pass' 2>/dev/null || true
    timeout 2 chvt 1 2>/dev/null || true
    saved="200"
    [ -r "$OLED_BL_SAVE" ] && read -r saved < "$OLED_BL_SAVE" 2>/dev/null || true
    if [ -z "$saved" ] || [ "$saved" -lt 40 ] 2>/dev/null; then saved="160"; fi
    rm -f "$OLED_BL_SAVE"
    if [ -w /sys/class/vtconsole/vtcon1/bind ]; then
        echo 1 > /sys/class/vtconsole/vtcon1/bind 2>/dev/null || true
    fi
    if [ -w /sys/class/graphics/fb0/blank ]; then
        echo 1 > /sys/class/graphics/fb0/blank 2>/dev/null || true
        sleep 0.2
        echo 0 > /sys/class/graphics/fb0/blank 2>/dev/null || true
    fi
    bl=$(find_oled_bl || true)
    if [ -n "$bl" ]; then
        echo "$saved" > "$bl" 2>/dev/null || true
    fi
    if systemctl is-enabled --quiet nodectl-ui.service 2>/dev/null; then
        systemctl reset-failed nodectl-ui.service 2>/dev/null || true
        systemctl start --no-block nodectl-ui.service 2>/dev/null || true
        log "Restored NodeCtl OLED touch UI on VT1"
    else
        /usr/local/bin/hotdogb-dash wake 0 >/dev/null 2>&1 || true
        systemctl reset-failed hotdogb-stats-screen.service 2>/dev/null || true
        systemctl start --no-block hotdogb-stats-screen.service 2>/dev/null || true
        log "Restored standalone OLED dashboard on VT1"
    fi
}

case "${1:-sync}" in
    pre-dock)    pre_dock ;;
    post-undock) post_undock ;;
    start)
        [ "$DP_SESSION" = "none" ] && exit 0
        systemctl start --no-block hotdogb-dp-session.service
        ;;
    stop)
        systemctl stop hotdogb-dp-session.service
        ;;
    sync)
        if dp_is_connected; then
            [ "$DP_SESSION" = "none" ] && exit 0
            if ! systemctl is-active --quiet hotdogb-dp-session.service; then
                systemctl start --no-block hotdogb-dp-session.service
            fi
        else
            if systemctl is-active --quiet hotdogb-dp-session.service || [ -f "$OLED_BL_SAVE" ]; then
                systemctl stop --no-block hotdogb-dp-session.service
            fi
        fi
        ;;
    status)
        if systemctl is-active --quiet hotdogb-dp-session.service; then
            echo "Docked DP/HDMI desktop session: RUNNING (systemd hotdogb-dp-session.service, mode=$DP_SESSION)"
        else
            echo "Docked DP/HDMI desktop session: STOPPED (standalone zero-overhead VPS mode; configured=$DP_SESSION)"
        fi
        ;;
    *)
        echo "Usage: $0 {start|stop|sync|status|pre-dock|post-undock}" >&2
        exit 2
        ;;
esac
EOF
chmod 755 "$ROOTFS/usr/local/bin/hotdogb-dp-session.sh"

# udev rules: automatic DP/HDMI hotplug launch & ignore phone touchscreen in libinput/KWin
# (hotdogb-touch-ctrl.py reads raw /dev/input/event2 directly, so OLED tap wake stays 100% working!)
mkdir -p "$ROOTFS/etc/udev/rules.d"
cat > "$ROOTFS/etc/udev/rules.d/97-hotdogb-usb-role.rules" <<'EOF'
ACTION=="change", SUBSYSTEM=="typec", KERNEL=="port0", RUN+="/usr/local/bin/hotdogb-usb-gadget.sh"
EOF
cat > "$ROOTFS/etc/udev/rules.d/98-hotdogb-touchscreen.rules" <<'EOF'
SUBSYSTEM=="input", KERNEL=="event*", ATTRS{name}=="Synaptics S3706A", ENV{LIBINPUT_IGNORE_DEVICE}="1"
EOF
cat > "$ROOTFS/etc/udev/rules.d/99-hotdogb-dp-hotplug.rules" <<'EOF'
ACTION=="change", SUBSYSTEM=="drm", ENV{HOTPLUG}=="1", RUN+="/usr/local/bin/hotdogb-dp-session.sh sync"
EOF

# --- systemd units ---
UNIT_DIR="$ROOTFS/etc/systemd/system"
mkdir -p "$UNIT_DIR"

cat > "$UNIT_DIR/hotdogb-firstboot.service" <<'EOF'
[Unit]
Description=OnePlus 7T first-boot 95.7 GiB UFS rootfs expand
DefaultDependencies=no
After=local-fs.target
Before=multi-user.target

[Service]
Type=oneshot
ExecStart=/usr/local/bin/hotdogb-firstboot.sh
RemainAfterExit=yes

[Install]
WantedBy=multi-user.target
EOF

cat > "$UNIT_DIR/hotdogb-usb-gadget.service" <<'EOF'
[Unit]
Description=OnePlus 7T composite USB gadget (NCM 172.16.42.1 + ACM ttyGS0)
After=local-fs.target systemd-udev-settle.service
Before=network-pre.target dnsmasq.service sshd.service
Wants=network-pre.target

[Service]
Type=oneshot
ExecStart=/usr/local/bin/hotdogb-usb-gadget.sh
RemainAfterExit=yes

[Install]
WantedBy=multi-user.target
EOF

cat > "$UNIT_DIR/rmtfs.service" <<'EOF'
[Unit]
Description=Qualcomm Remote Filesystem Service (read-only NV)
After=systemd-modules-load.service tqftpserv.service
Wants=tqftpserv.service

[Service]
Type=simple
ExecStartPre=/bin/sh -c 'for i in $(seq 1 30); do [ -e /dev/disk/by-partlabel/modemst1 ] && [ -e /sys/class/remoteproc/remoteproc0/state ] && grep -qx running /sys/class/remoteproc/remoteproc2/state 2>/dev/null && break; sleep 0.25; done; sleep 2'
ExecStart=/usr/bin/rmtfs -r -P -s
Restart=on-failure
RestartSec=2

[Install]
WantedBy=multi-user.target
EOF

cat > "$UNIT_DIR/tqftpserv.service" <<'EOF'
[Unit]
Description=Qualcomm Trivial QMI FTP Server
After=local-fs.target

[Service]
Type=simple
ExecStart=/usr/bin/tqftpserv
Restart=on-failure
RestartSec=2

[Install]
WantedBy=multi-user.target
EOF

cat > "$UNIT_DIR/hotdogb-wifi.service" <<'EOF'
[Unit]
Description=OnePlus 7T WCN3990 Wi-Fi bringup (rmtfs/tqftpserv -> MPSS -> ath10k_snoc)
After=rmtfs.service tqftpserv.service
Wants=rmtfs.service tqftpserv.service
Before=NetworkManager.service

[Service]
Type=oneshot
ExecStart=/usr/local/bin/hotdogb-wifi-bringup.sh
RemainAfterExit=yes

[Install]
WantedBy=multi-user.target
EOF

cat > "$UNIT_DIR/hotdogb-bt-init.service" <<'EOF'
[Unit]
Description=OnePlus 7T WCN3990 deterministic BD_ADDR provisioning
After=systemd-udev-settle.service
Before=bluetooth.service

[Service]
Type=oneshot
ExecStart=/usr/local/bin/hotdogb-bt-init.sh
RemainAfterExit=yes

[Install]
WantedBy=multi-user.target
EOF

cat > "$UNIT_DIR/hotdogb-watchdog.service" <<'EOF'
[Unit]
Description=OnePlus 7T APSS hardware watchdog heartbeat
After=systemd-udevd.service

[Service]
Type=simple
ExecStart=/usr/local/bin/hotdogb-watchdog.sh
Restart=always
RestartSec=2
TimeoutStopSec=3

[Install]
WantedBy=multi-user.target
EOF

cat > "$UNIT_DIR/hotdogb-qbootctl.service" <<'EOF'
[Unit]
Description=Health-gated Android A/B slot commit via qbootctl
After=sshd.service hotdogb-usb-gadget.service

[Service]
Type=oneshot
ExecStart=/usr/local/bin/hotdogb-qbootctl.sh
RemainAfterExit=yes

[Install]
WantedBy=multi-user.target
EOF

cat > "$UNIT_DIR/hotdogb-charge-guard.service" <<'EOF'
[Unit]
Description=OnePlus 7T 24/7 Battery Charge-Limit (50-60%) & 45C Thermal Guard
After=local-fs.target

[Service]
Type=simple
ExecStart=/usr/local/bin/hotdogb-charge-guard.sh
Restart=always
RestartSec=5

[Install]
WantedBy=multi-user.target
EOF

cat > "$UNIT_DIR/hotdogb-thermal-cap.service" <<'EOF'
[Unit]
Description=OnePlus 7T SM8150-AC Thermal Frequency Cap Daemon
After=local-fs.target

[Service]
Type=simple
ExecStart=/usr/local/bin/hotdogb-thermal-cap.sh
Restart=always
RestartSec=5

[Install]
WantedBy=multi-user.target
EOF

cat > "$UNIT_DIR/hotdogb-touch-ctrl.service" <<'EOF'
[Unit]
Description=OnePlus 7T Synaptics S3706A Touch + Hardware Key Wake Controller
After=local-fs.target systemd-udevd.service

[Service]
Type=simple
ExecStart=/usr/bin/python3 /usr/local/bin/hotdogb-touch-ctrl.py
Restart=always
RestartSec=3

[Install]
WantedBy=multi-user.target
EOF

cat > "$UNIT_DIR/hotdogb-stats-screen.service" <<'EOF'
[Unit]
Description=OnePlus 7T 1080x2400 OLED Split Dashboard & Interactive Console on VT1
After=local-fs.target hotdogb-usb-gadget.service systemd-user-sessions.service
Conflicts=getty@tty1.service

[Service]
Type=simple
StandardInput=tty
StandardOutput=tty
StandardError=journal
TTYPath=/dev/tty1
TTYReset=yes
TTYVHangup=yes
ExecStart=/usr/local/bin/hotdogb-console.sh
Restart=always
RestartSec=2

[Install]
WantedBy=multi-user.target
EOF

# On-demand GPU-accelerated KDE Plasma 6 Wayland session (NOT enabled at boot -> 0 standalone overhead!)
cat > "$UNIT_DIR/hotdogb-dp-session.service" <<EOF
[Unit]
Description=OnePlus 7T On-Demand GPU-Accelerated KDE Plasma 6 Wayland (Adreno 640)
After=systemd-user-sessions.service dbus.service NetworkManager.service bluetooth.service

[Service]
Type=simple
User=$DEV_USER
PAMName=login
TTYPath=/dev/tty7
StandardInput=tty
StandardOutput=journal
StandardError=journal
TTYReset=yes
Environment=XDG_SESSION_TYPE=wayland
Environment=XDG_SESSION_CLASS=user
Environment=XDG_CURRENT_DESKTOP=KDE
Environment=QT_QPA_PLATFORM=wayland
Environment=MOZ_ENABLE_WAYLAND=1
Environment=FD_MESA_DEBUG=noubwc,inorder,sysmem
Environment=KWIN_USE_BUFFER_AGE=0
Environment=KWIN_DRM_DEVICES=/dev/dri/card0
Environment=KWIN_DRM_PREFER_COLOR_DEPTH=24
ExecStartPre=+/usr/local/bin/hotdogb-dp-session.sh pre-dock
ExecStart=/usr/bin/startplasma-wayland
ExecStopPost=+/bin/sh -c 'trap "" HUP; /usr/local/bin/hotdogb-dp-session.sh post-undock </dev/null >/dev/null 2>&1'
KillMode=control-group
TimeoutStopSec=15
EOF

cat > "$UNIT_DIR/hotdogb-dp-boot.service" <<'EOF'
[Unit]
Description=Load USB-C DisplayPort alt-mode after msm/DSI-1 init and sync KDE Plasma session
After=multi-user.target hotdogb-stats-screen.service nodectl-ui.service

[Service]
Type=oneshot
ExecStart=/bin/sh -c 'for i in $(seq 1 20); do [ -e /sys/class/drm/card0-DSI-1/status ] && break; sleep 0.25; done; sleep 1; modprobe typec_displayport 2>/dev/null || true; for i in $(seq 1 12); do grep -qx connected /sys/class/drm/card*-DP-*/status 2>/dev/null && break; sleep 0.5; done; /usr/local/bin/hotdogb-dp-session.sh sync'

[Install]
WantedBy=multi-user.target
EOF

# Enable systemd user linger so PipeWire/WirePlumber bring up Built-in Stereo Speakers on boot
mkdir -p "$ROOTFS/var/lib/systemd/linger"
touch "$ROOTFS/var/lib/systemd/linger/$DEV_USER"

# Optional NodeCtl Qt6/QML OLED Touch UI (ENABLE_NODECTL=1) vs classic tmux OLED console (ENABLE_NODECTL=0)
if [ "$ENABLE_NODECTL" = "1" ]; then
    echo "=== Installing NodeCtl Qt6 OLED Touch UI (ENABLE_NODECTL=1) ==="
    mkdir -p "$ROOTFS/etc/nodectl"
    install -m 644 "$REPO_DIR/rootfs-overlay/etc/nodectl/kms.json" "$ROOTFS/etc/nodectl/kms.json"
    install -m 755 "$REPO_DIR/rootfs-overlay/usr/local/bin/nodectl-launch.sh" "$ROOTFS/usr/local/bin/nodectl-launch.sh"
    install -m 644 "$REPO_DIR/rootfs-overlay/etc/systemd/system/nodectl-ui.service" "$UNIT_DIR/nodectl-ui.service"
    if [ -n "$NODECTL_BIN" ] && [ -x "$NODECTL_BIN" ]; then
        install -m 755 "$NODECTL_BIN" "$ROOTFS/usr/local/bin/nodectl"
    elif [ -d "$REPO_DIR/nodectl" ]; then
        cp -a "$REPO_DIR/nodectl" "$ROOTFS/tmp/nodectl-src"
        chroot "$ROOTFS" /bin/bash -Eeuo pipefail -c '
            cmake -S /tmp/nodectl-src -B /tmp/nodectl-build -G Ninja -DCMAKE_BUILD_TYPE=Release
            cmake --build /tmp/nodectl-build --parallel
            install -m 755 /tmp/nodectl-build/nodectl /usr/local/bin/nodectl
            rm -rf /tmp/nodectl-src /tmp/nodectl-build
        '
    fi
fi

# Pin fallback DNS resolvers for Docker so containers started before Wi-Fi DHCP don't cache 127.0.0.1
mkdir -p "$ROOTFS/etc/docker"
cat > "$ROOTFS/etc/docker/daemon.json" <<'EOF'
{"dns": ["1.1.1.1", "9.9.9.9"]}
EOF

# Enable all core VPS services & mask getty@tty1 so OLED UI owns tty1 cleanly
chroot "$ROOTFS" /bin/bash -Eeuo pipefail -c "
systemctl mask getty@tty1.service
systemctl disable systemd-networkd.service systemd-networkd.socket systemd-networkd-wait-online.service 2>/dev/null || true
systemctl enable \
    hotdogb-firstboot.service \
    hotdogb-usb-gadget.service \
    dnsmasq.service \
    rmtfs.service \
    tqftpserv.service \
    hotdogb-wifi.service \
    NetworkManager.service \
    sshd.service \
    systemd-timesyncd.service \
    hotdogb-bt-init.service \
    bluetooth.service \
    hotdogb-watchdog.service \
    hotdogb-qbootctl.service \
    hotdogb-charge-guard.service \
    hotdogb-thermal-cap.service \
    hotdogb-dp-boot.service \
    docker.service \
    nftables.service
if [ '$ENABLE_NODECTL' = '1' ] && [ -x /usr/local/bin/nodectl ]; then
    systemctl enable nodectl-ui.service
else
    systemctl enable hotdogb-touch-ctrl.service hotdogb-stats-screen.service
fi
"

# Clean pacman cache & QEMU binary before imaging; re-enable CheckSpace for live phone
sed -i 's/^#CheckSpace/CheckSpace/' "$ROOTFS/etc/pacman.conf"
rm -rf "$ROOTFS/var/cache/pacman/pkg/"* "$ROOTFS/usr/bin/qemu-aarch64-static"

echo "=== [8/8] Packing ext4 & Android sparse image for fastboot flash userdata ==="
cleanup
trap - EXIT

USED_MB=$(du -sm "$ROOTFS" | awk '{print $1}')
if [ "$((USED_MB + 512))" -gt "$IMG_SIZE_MB" ]; then
    IMG_SIZE_MB=$((USED_MB + 1024))
fi
echo "Rootfs size: ${USED_MB} MiB -> creating ${IMG_SIZE_MB} MiB ext4 image..."
rm -f "$RAW_EXT4" "$RELEASE_OUT/userdata-hotdogb-arch.simg"
truncate -s "${IMG_SIZE_MB}M" "$RAW_EXT4"
mkfs.ext4 -F -L hotdogb-arch -d "$ROOTFS" "$RAW_EXT4"
img2simg "$RAW_EXT4" "$RELEASE_OUT/userdata-hotdogb-arch.simg"
rm -f "$RAW_EXT4"

ls -lh "$RELEASE_OUT/userdata-hotdogb-arch.simg"
echo "=== DONE: $RELEASE_OUT/userdata-hotdogb-arch.simg ==="
