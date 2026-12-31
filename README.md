# GL.iNet GL-MT6000 (OpenWrt 25.12.7) RTL8221B Giga-Lite Module

OpenWrt `25.12.7` (`mediatek/filogic`, Linux `6.12.122`, `aarch64_cortex-a53`) 순정 펌웨어를 유지한 채 GL-MT6000의 RTL8221B-VB-CG 2.5GbE PHY에서 Realtek Giga-Lite(2-pair UTP, 500Mbps) 관련 레지스터 제어 및 속도 매핑을 적용하기 위한 Out-of-tree 커널 모듈(`kmod-rtl8221b-gigalite`)입니다.

## 검증 환경

- **통신사**: KT (SKB, LG U+ 등 타 통신사 환경은 **미검증**)
- **장비 / 펌웨어**: GL.iNet GL-MT6000, OpenWrt `25.12.7` (`mediatek/filogic`, Linux `6.12.122`)

> 타 통신사 환경에서는 상위 장비의 Giga-Lite(2-pair 500M) 협상 방식이나 사설 OAM 요구 여부에 따라 동작이 다를 수 있습니다.

## 빠른 설치 (apk)

[Releases](https://github.com/ahmtemjoah/gl-mt6000-rtl8221b-gigalite/releases/latest)에서 `.apk`를 받아 라우터에 바로 설치합니다:

```sh
scp -O ./kmod-rtl8221b-gigalite-6.12.122.1.0-r1.apk root@<라우터IP>:/tmp/
ssh root@<라우터IP> 'apk add --allow-untrusted /tmp/kmod-rtl8221b-gigalite-6.12.122.1.0-r1.apk && reboot'
```

재부팅 후 자동 로드 확인:
```sh
cat /proc/rtl8221b_gigalite | head -3
```

제거(원복)는 아래 [5) 정상 동작 확인 후 영구 설치](#5-정상-동작-확인-후-영구-설치-apk) 절의 "영구 설치 제거" 명령을 사용하세요.

> ⚠️ OpenWrt 펌웨어 업데이트(Attended Sysupgrade 등) 시에는 [업데이트 주의 사항](#openwrt-펌웨어-업데이트-시-주의-attended-sysupgrade-등)을 먼저 확인하세요.

## 디렉터리 구조

- `kmod-rtl8221b-gigalite/` — OpenWrt SDK 커널 패키지 및 소스 (`src/rtl8221b_gigalite.c`, `src/Makefile`, `Makefile`)
- `scripts/setup_sdk.sh` — WSL2 Ubuntu-24.04 환경에서 OpenWrt `25.12.7` SDK 설치 스크립트
- `scripts/build_kmod_sdk.sh` — SDK를 이용해 `.ko` 및 `.apk` 빌드 + ELF / `modinfo` / `Module.symvers` 검증 스크립트
- `dist/` — 빌드 결과물
  - `dist/rtl8221b_gigalite.ko` (`163K`, `vermagic: 6.12.122 SMP mod_unload aarch64`)
  - 빌드 산출물(`.ko`, `.apk`)은 저장소에 커밋하지 않고 **GitHub Releases**에 첨부합니다. 아래 Releases 링크에서 OS/버전에 맞는 파일을 받으세요. (`apk`는 `/etc/modules.d/45-rtl8221b-gigalite` `conffiles` 포함)

## 동작 원리

1. OpenWrt 25.12.7 `mediatek/filogic` 커널은 `CONFIG_REALTEK_PHY=y`로 커널 내장되어 있어 `realtek.ko` 교체가 불가능합니다.
2. 이 모듈은 MDIO 버스에서 RTL8221B-VB-CG (`mdio-bus:01`=WAN `eth1`, `mdio-bus:07`=LAN `lan1`) `phy_device`를 찾아 기본은 **WAN(`phy_mask=0x1`)만** 대상에 붙습니다.
3. `phydev->drv`를 래핑(`config_init`, `config_aneg`, `read_status`, `get_rate_matching`)하여 링크 재협상/리셋/인터페이스 업다운 후에도 Giga-Lite 설정이 유지되도록 합니다.
   - `MMD 31` `0xa428` `BIT(9)` (`0x0200`): Giga-Lite (500M) 활성화
   - `MMD 31` `0xa5ea` `BIT(0)` (`0x0001`): 2.5G-Lite (1G 2-pair) 옵션 (`lite_2g5` 기본 `true`, `BIT(1)`은 건드리지 않음)
   - `decode_lite_physr()`: 표준 `rtlgen_decode_speed()`가 `SPEED_UNKNOWN`으로 빠뜨리는 비표준 `0xa434` (`RTL_VND2_PHYSR`) 코드를 디코딩합니다(`0x0030` 500M Giga-Lite → `resolve_lite_speed()`, `0x0230` 2.5G-Lite → `SPEED_1000` 고정, `0x0600`/`0x0610` 실험 코드). `serdes_mode=2`(`RATE_MATCH_PAUSE`)에서는 `phylink_link_up()`이 MAC/PCS에 `SPEED_2500` 및 `rx_pause=true`를 전달하며, 여기서의 `phydev->speed` 매핑은 `SPEED_UNKNOWN` 방지 및 SGMII 폴백 속도 제공 역할을 합니다.
   - 주의 (`phydev->lock` 비보유 `phylib` IRQ/RCU 접근 방어): 안전 언로드를 위해 `rmmod` 전 반드시 해당 인터페이스를 내리세요 (`ip link set <if> down`). `lan1`은 `down` 시 소프트웨어 `phy_suspend()`만 수행되므로 `rmmod` 시 일시 `resume` 후 `0xa428`/`0x697a`/EEE를 복구하고 다시 `suspend`합니다.

## 모듈 파라미터

| 파라미터 | 기본값 | 런타임 변경 | 설명 |
|---|---:|---:|---|
| `phy_mask` | `0x1` | 로드 시(`0444`) | `0x1`=WAN(`eth1`), `0x3`=WAN+LAN1(`lan1`) |
| `giga_lite` | `true` | 가능(`0644`) | Realtek Giga-Lite (`0xa428 BIT9`) 활성화 |
| `lite_2g5` | `true` | 가능(`0644`) | Realtek 2.5G-Lite (`0xa5ea BIT0`) 활성화 (기본) |
| `eee_mode` | `0` | 가능(`0644`) | `-1`=유지, `0`=EEE 끄기(기본), `1`=EEE 강제 켜기 |
| `serdes_mode` | `2` | 가능(`0644`) | `0x697a`: `-1`=유지, `0`=2500base-x/SGMII 자동전환, `2`=2500BASE-X Rate Adapter(`RATE_MATCH_PAUSE`, 기본값) |
| `lite_mac_speed` | `1000` | 가능(`0644`) | Lite PHYSR 코드(`0x0030` 등) 수신 시 MAC에 보고할 속도(`100`/`1000`/`2500`) |
| `force_gbcr` | `false` | 가능(`0644`) | `0xa412` (`GBCR`) `1000FULL` 비트 강제 유지 |
| `disable_aldps` | `false` | 가능(`0644`) | `0xa430` ALDPS 절전 비트 해제 |
| `hook_driver` | `true` | 로드 시(`0444`) | `phydev->drv` 콜백 래핑 여부 |
| `restart_aneg` | `true` | 가능(`0644`) | 설정 변경 시 자동 협상 재시작 여부 |
| `force_physr_link` | `false` | 가능(`0644`) | C45 링크=0이고 `0xa434` 링크=1일 때 강제 링크업 처리 |
| `debug` | `true` | 가능(`0644`) | `dmesg` 디버그 로그 출력 |

런타임 변경 예 (기본값 `lite_2g5=1`, `eee_mode=0`을 바꾸는 경우):
```sh
echo 0 > /sys/module/rtl8221b_gigalite/parameters/lite_2g5
echo 1 > /sys/module/rtl8221b_gigalite/parameters/eee_mode
```

## GL-MT6000 실장비 테스트 (안전한 임시 로드 방식 권장)

영구 패키지(`apk`) 설치 전 반드시 `.ko`만 `/tmp/`로 옮겨 테스트하세요. 문제가 생겨도 재부팅하면 순정 상태로 즉시 복구됩니다.

### 1) 사전 정리 (수동 테스트 직후 재부팅을 안 했다면 필수)

이전 수동 테스트에서 `0xa5ea`에 `0x62b3`(`BIT(1)` 포함)을 썼다면 먼저 순정 기본값 `0x62b0`으로 되돌리거나 공유기를 한 번 재부팅하세요:

```sh
mdio mdio-bus mmd 1:31 raw 0xa5ea 0x62b0
```

### 2) 파일 전송 및 모듈 로드

Windows PC(PowerShell 등)에서 라우터(`192.168.x.1`)로 복사:
```sh
scp -O ./dist/rtl8221b_gigalite.ko root@<라우터IP>:/tmp/
```

라우터 SSH에서 로드 및 상태 확인:
```sh
insmod /tmp/rtl8221b_gigalite.ko
ip link set eth1 down
sleep 5
ip link set eth1 up
sleep 5
cat /proc/rtl8221b_gigalite
dmesg | grep rtl8221b
ethtool eth1
```

> 참고: `ip link set eth1 down; sleep 5; ip link set eth1 up`는 상대방(벽 단자/스위치) 포트에 래치된 `10/100` 강제 다운시프트 상태를 해제하고 Link Partner 광고에 `1000baseT/Full`이 다시 올라오는지 확인하기 위해 필요합니다.

### 3) 조합 테스트 (500M 미동작 시 순서대로 확인)

```sh
# 조합 A: EEE 활성화 (일부 Giga-Lite 장비/단자는 802.3az EEE 또는 재협상이 필요)
echo 1 > /sys/module/rtl8221b_gigalite/parameters/eee_mode
sleep 5
cat /proc/rtl8221b_gigalite && ethtool eth1

# 조합 B: 2.5G-Lite (0xa5ea BIT0) — 기본 활성화 (꺼져 있다면 다시 켜기)
echo 1 > /sys/module/rtl8221b_gigalite/parameters/lite_2g5
sleep 5
cat /proc/rtl8221b_gigalite && ethtool eth1

# 조합 C: ALDPS 끄기
echo 1 > /sys/module/rtl8221b_gigalite/parameters/disable_aldps
sleep 5
cat /proc/rtl8221b_gigalite && ethtool eth1
```

### 4) 언로드 / 원복 (재부팅 불필요)

언로드 레이스 차단과 `phylink`/Pause 상태의 완전한 초기화를 위해 반드시 인터페이스를 내린 뒤 `rmmod`하고 다시 올립니다:

```sh
ip link set eth1 down && rmmod rtl8221b_gigalite && ip link set eth1 up
# lan1(phy_mask=0x2 또는 0x3) 사용 시 (Wi-Fi 또는 lan2~5 접속 상태에서 실행):
# ip link set lan1 down && rmmod rtl8221b_gigalite && ip link set lan1 up
```

> 참고: 언로드 시 Giga-Lite(`0xa428`), 2.5G-Lite(`0xa5ea`), EEE, SerDes(`0x697a`)는 순정 값으로 원복되지만, 런타임으로 켠 `disable_aldps`(0xa430 절전 비트 해제)와 `force_gbcr`(0xa412 1000FULL 비트 강제)의 PHY 레지스터 변경은 원복되지 않습니다. 두 파라미터는 기본값이 `false`라 평소 사용 시 영향이 없으며, 순정 상태가 필요하면 재부팅하세요.

### 5) 정상 동작 확인 후 영구 설치 (`apk`)

> 참고: MediaTek + RTL8221B Linux 6.12 환경에서 100TX/1000T EEE 활성 시 TX 손실 보고 사례가 있어 기본값은 `eee_mode=0`(EEE 끄기), `lite_2g5=true`(2.5G-Lite `0xa5ea BIT0` 활성)입니다. 다른 값으로 바꾸려면 `/etc/modules.d/45-rtl8221b-gigalite`에 `rtl8221b_gigalite eee_mode=-1 lite_2g5=0` 형태로 지정하세요(`conffiles`로 보존됨).

Releases에서 받은 `.apk` 파일을 라우터로 복사해 설치합니다:

```sh
scp -O ./kmod-rtl8221b-gigalite-6.12.122.1.0-r1.apk root@<라우터IP>:/tmp/
ssh root@<라우터IP> 'apk add --allow-untrusted /tmp/kmod-rtl8221b-gigalite-6.12.122.1.0-r1.apk && reboot'
```

재부팅 후 자동 로드(`AUTOLOAD 45`) 확인:

```sh
cat /etc/modules.d/45-rtl8221b-gigalite
cat /proc/rtl8221b_gigalite | head -3
```

영구 설치 제거(원복):

```sh
ip link set eth1 down
rmmod rtl8221b_gigalite
ip link set eth1 up
apk del --purge kmod-rtl8221b-gigalite
reboot
```

## OpenWrt 펌웨어 업데이트 시 주의 (Attended Sysupgrade 등)

이 모듈은 Out-of-tree 커널 모듈이라 순정 펌웨어 이미지에 포함되지 않습니다. **Attended Sysupgrade(ASU) 등으로 펌웨어를 업데이트할 때 설치된 커스텀 kmod가 패키지 목록에 남아 있으면 이미지 생성(의존성 검사)이 실패하거나 충돌할 수 있습니다.** 업데이트 전에 반드시 모듈을 제거하세요:

```sh
ip link set eth1 down
rmmod rtl8221b_gigalite
ip link set eth1 up
apk del --purge kmod-rtl8221b-gigalite
reboot
```

**업데이트 후에는 새 펌웨어 버전에 맞는 SDK로 재컴파일이 필요합니다.** 커널 버전이 바뀌면 vermagic이 달라져 기존 `.ko`는 로드되지 않습니다(`Invalid module format`).

1. `uname -r`로 새 펌웨어의 커널 버전 확인
2. Releases에 새 커널 버전용 빌드가 이미 올라와 있는지 먼저 확인 (없으면 3~4 진행)
3. `scripts/setup_sdk.sh`의 `SDK_URL`/`SDK_TAR`을 새 버전으로 수정해 실행해 SDK 설치
4. `scripts/build_kmod_sdk.sh`로 재빌드 → 새 `.apk`를 [빠른 설치](#빠른-설치-apk) 절과 같은 방식으로 설치

## 재빌드 방법 (WSL2 Ubuntu-24.04)

```bash
# 저장소 루트 디렉터리에서 실행
bash ./scripts/build_kmod_sdk.sh
```
