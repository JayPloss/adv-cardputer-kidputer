#include <Arduino.h>
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <M5Cardputer.h>
#include <Preferences.h>
#include "changelog.h"
#include "apps/time/clock_apps.h"
#include "apps/time/clock_trust.h"
#include "apps/time/morning.h"
#include "apps/time/school_days.h"
#ifdef EMU_HEAP_START
// The runtime emulator's build only: stand-ins for the device functions it can't model (the list and why are there).
#include "../tools/not-emulated.h"
#endif
#include "apps/chat/fox_finding.h"
#include "apps/system/french_keyboard.h"
#include "apps/system/places.h"
#include "apps/remote/remote_control.h"
#include "apps/chat/outbox.h"
#include "apps/chat/voice_codec.h"
#include <WebSocketsClient.h>
#include <SD.h>
#include <SPI.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <esp_sntp.h>
#include <esp_sleep.h>
#include <driver/gpio.h>
#include <mbedtls/gcm.h>
#include <algorithm>
#include <array>
#include <deque>
#include <ctime>
#include <vector>

#if __has_include("music_secrets.h")
#include "music_secrets.h"
#endif
#include "apps/system/keypress_song.h"
#include "apps/media/media_player.h"
#include "apps/media/music_library.h"
#include "os.h"
#include "shared_text.h"
#include <new>
#include "splash_logo.h"

#ifndef SUPACHAT_DEVICE_NAME
#define SUPACHAT_DEVICE_NAME "Albie"
#endif
#ifndef SUPACHAT_DEVICE_ID
#define SUPACHAT_DEVICE_ID "albie"
#endif

namespace {
constexpr char kApiBase[] = "https://supachat.net";
constexpr char kApiHost[] = "supachat.net";
// SHA-256 fingerprint of supachat.net's leaf certificate, issued 2026-12-08, expiring 2027-03-08.
// Since v0.57 this is only the fallback: connections first check the certificate chain against
// ISRG Root X1 (kRootCa), which survives Caddy's renewals. A leaf pin breaks at every renewal:
// v0.48 pinned the August certificate and has reached no server since Caddy replaced it on Oct 9.
// The pin still helps while the clock is unset (chain checks need the date).
constexpr char kTlsFingerprint[] = "5E A9 47 35 B2 0A 9E F5 09 13 77 FD B1 C1 17 11 AE 4C 16 AC 5B 8E 7D A7 1C 04 EB 66 50 45 63 55";
constexpr char kDeviceName[] = SUPACHAT_DEVICE_NAME;
constexpr char kDeviceId[] = SUPACHAT_DEVICE_ID;
#if defined(SUPACHAT_LANGUAGE_FR)
constexpr bool kBuildFrenchDefault = true;
#else
constexpr bool kBuildFrenchDefault = false;
#endif
bool frenchUi = kBuildFrenchDefault;
SharedText<8> languageOverride{"auto"};
const char *uiText(const char *english, const char *french) { return frenchUi ? french : english; }

// Jay's reading mode (Fn+J, on every Cardputer): large type in chat and the song and book lists, for reading
// what a child shows without glasses. The keys work as usual. Fn+J again, or 10 minutes, ends it.
bool readingMode = false;
uint32_t readingSince = 0;
constexpr uint32_t kReadingMs = 10 * 60000;
void setReadingMode(bool on) { readingMode = on; readingSince = millis(); }
// The library's and the player's failure texts are English; a French device shows these.
const char *failureText(const char *english) {
  static const char *const kFrench[][2] = {
      {"CARD NOT READ: LOW RAM", "CARTE NON LUE: MEMOIRE"},
      {"NOT AN MP3", "PAS UN MP3"},
      {"MP2, NOT MP3", "MP2, PAS UN MP3"},
      {"8-12 KHZ MP3: UNSUPPORTED", "MP3 8-12 KHZ: NON LU"},
      // v0.72: MUSIQUE's choices show these on a French device (they came out in English).
      {"NO WIFI", "PAS DE WI-FI"},
      {"NO SERVER", "PAS DE SERVEUR"},
      {"SERVER ERROR", "ERREUR DU SERVEUR"},
      {"SERVER NOT SET UP", "SERVEUR NON CONFIGURE"},
      {"OUT OF MEMORY", "MEMOIRE PLEINE"},
      {"NO CONNECTION", "PAS DE CONNEXION"},
      {"BAD REPLY", "REPONSE ILLISIBLE"},
      {"LOGIN REFUSED", "CONNEXION REFUSEE"},
      {"STREAM STALLED", "LECTURE BLOQUEE"},
      {"FILE NOT FOUND", "FICHIER INTROUVABLE"},
      {"NOT ON CARD", "PAS SUR LA CARTE"},
  };
  if (frenchUi) for (const auto &pair : kFrench) if (!strcmp(english, pair[0])) return pair[1];
  return english;
}
constexpr char kFirmwareVersion[] = "v0.72";
// The author of the device's own notes to its owner: no account has this id.
constexpr char kNoticeAuthor[] = "kidputer";
// Lyrics show only when asked for: L (lyrics) in English, P (paroles) in French, turns them on and off; remembered.
bool lyricsWanted = false;
// The music player's modes, remembered: shuffle (M, MIX / MELANGER) and repeat (R, REPEAT / REPETER: off,
// the whole list, one song). Books always play in order.
enum class Repeat : uint8_t { Off, All, One };
Repeat repeatMode = Repeat::Off;
bool shuffleOn = false;
bool wrapRequested = false;
// D DELETE / E EFFACER on a song from the card asks first; Enter confirms (playerKeys).
bool deleteAsked = false;  // repeat-all asked the card for its first song once: no loop on an empty folder
constexpr size_t kMessageLimit = 140;
constexpr size_t kHistoryLimit = 100;  // What the first sync fetches; older pages go to the card.
constexpr size_t kRamMessageLimit = 40;
constexpr size_t kShrunkMessages = 5;
constexpr uint32_t kToneIntervalMs = 40;
constexpr uint32_t kToneDurationMs = 180;
// Three volumes, each its own NVS key (v0.67). The speaker's master stays at full; each sound sets
// its own channel's volume, since M5Unified squares both and multiplies them.
//   MEDIA:  music, books, the morning brief, voice messages. 0 is mute, then 20 steps.
//   SYSTEM: key tones, notifications, warning beeps. MUTE LOW MEDIUM HIGH MAX, as the old setting was.
//   ALARM:  the alarm, timer and screen-time rings. LOW to MAX, no mute; every ring climbs to MAX in 30 s.
constexpr uint8_t kMediaSteps = 20;
constexpr uint8_t kDefaultMediaLevel = 15;   // the old HIGH
constexpr uint8_t kDefaultSystemLevel = 3;   // HIGH
constexpr uint8_t kDefaultAlarmLevel = 2;    // MEDIUM: the floor the alarm had before
constexpr uint8_t kAlarmFloorLevel = 1;      // LOW: a ring is never silent
constexpr uint8_t kVolumeValues[] = {0, 64, 128, 192, 255};
constexpr char const *kVolumeNames[] = {"MUTE", "LOW", "MEDIUM", "HIGH", "MAX"};
constexpr char const *kVolumeNamesFr[] = {"MUET", "BAS", "MOYEN", "FORT", "MAX"};
constexpr uint32_t kRenderIntervalMs = 50;
constexpr uint32_t kWifiRetryMs = 30000;
constexpr uint32_t kSyncPollMs = 3000;
constexpr uint32_t kMediaSyncPollMs = 60000;
constexpr uint32_t kBookmarkEveryMs = 30000;
constexpr uint32_t kBookSkipSeconds = 30;
constexpr uint32_t kBatterySampleMs = 1000;
// The shown level climbs at most 1% a minute (60% an hour), above any real charge, so it keeps up
// with a charging cell. At 1% per 3 minutes it showed 25% to 45% for an hour that took the cell
// from 25% to 65%, in charging mode as in normal use (emulator scenarios charge-normal, charge-charging).
constexpr uint32_t kBatteryRiseStepMs = 60000;
constexpr uint32_t kBatteryFastRiseStepMs = 10000;
constexpr uint32_t kPowerIdleAfterInputMs = 5000;
constexpr size_t kPowerTrendSamples = 6;
constexpr int kPowerTrendMinimumRiseMv = 15;
constexpr int kPowerTrendNoiseToleranceMv = 3;
constexpr uint32_t kBatteryFallStepMs = 90000;
constexpr uint32_t kBatteryPersistMs = 300000;
constexpr uint32_t kChargePlotSampleMs = 300000;
constexpr size_t kChargePlotCapacity = 144;
constexpr uint32_t kChargeScreenTimeoutMs = 20000;
constexpr uint8_t kChargeBrightness = 24;
constexpr uint8_t kChargeDimBrightness = 0;
constexpr int kChargePlotMinMv = 3200;
constexpr int kChargePlotMaxMv = 4300;
constexpr int kChargeTrendThresholdMv = 12;
constexpr char kChargeLogPath[] = "/supachat-charge.csv";
constexpr char kChargeLogOldPath[] = "/supachat-charge-old.csv";
constexpr size_t kChargeLogMaxBytes = 256 * 1024;
constexpr uint32_t kSecureConnectTimeoutMs = 8000;
constexpr uint32_t kSyncBackoffMaxMs = 300000;
constexpr uint32_t kWifiRetryMaxMs = 300000;
constexpr size_t kScanListLimit = 24;
constexpr uint32_t kChatReconcileMs = 300000;
constexpr int kSyncBatchLimit = 20;
constexpr int kHistoryPageLimit = 20;
constexpr uint32_t kTimeWaitMs = 12000;
constexpr uint32_t kVoiceSampleRate = 8000;
constexpr size_t kVoiceMaxSamples = 40000;
constexpr size_t kVoiceFallbackSamples = 8000;
constexpr size_t kVoiceCaptureBlock = 160;
constexpr size_t kVoicePlaybackBlock = 1024;
constexpr char kVoiceClipPath[] = "/supachat-voice-last.pcm";
constexpr uint32_t kWalkieMaxMs = 30000;
constexpr uint32_t kPttReleaseDebounceMs = 500;
constexpr uint32_t kEspNowBeaconMs = 30000;
#ifdef SUPACHAT_NO_RADIO
// QEMU has no radio, and WiFi.mode() never returns there. Everything else runs as on the device.
constexpr bool kEspNowEnabled = false;
#else
constexpr bool kEspNowEnabled = true;
#endif
constexpr uint8_t kEspNowFallbackChannel = 1;
constexpr uint32_t kFoxPlaceRescanMs = 30000;
#if defined(SUPACHAT_DEVICE_EMMANUELLE) || defined(SUPACHAT_DEVICE_NAOMIE) || defined(SUPACHAT_DEVICE_ANDREW)
constexpr char kDefaultRoomId[] = "wolfpack";
constexpr char kDefaultRoomName[] = "Wolfpack";
#else
constexpr char kDefaultRoomId[] = "family";
constexpr char kDefaultRoomName[] = "Family";
#endif
constexpr gpio_num_t kSdSckPin = GPIO_NUM_40;
constexpr gpio_num_t kSdMisoPin = GPIO_NUM_39;
constexpr gpio_num_t kSdMosiPin = GPIO_NUM_14;
constexpr gpio_num_t kSdCsPin = GPIO_NUM_12;
constexpr uint32_t kBootTuneStepMs = 250;
constexpr uint32_t kBootTuneNoteMs = 145;
constexpr uint16_t kBootTuneFrequencies[] = {
    196, 247, 294, 392, 0, 294, 330, 294,
    247, 196, 220, 247, 294, 0, 392, 370,
    330, 262, 330, 392, 494, 440, 392, 0,
    196, 294, 392, 494, 587, 523, 392, 294,
    196, 247, 294, 392, 440, 392, 330, 294,
    220, 262, 330, 440, 0, 392, 330, 294,
    247, 294, 370, 494, 440, 392, 370, 330,
    262, 330, 392, 523, 0, 494, 440, 392,
    294, 370, 440, 587, 523, 494, 440, 392,
    330, 392, 494, 659, 0, 587, 523, 494,
    392, 330, 294, 247, 220, 247, 294, 330,
    440, 392, 330, 294, 0, 247, 294, 392,
    196, 294, 330, 392, 494, 392, 330, 294,
    220, 330, 392, 440, 523, 440, 392, 330,
    247, 370, 440, 494, 587, 494, 440, 370,
    262, 392, 494, 523, 659, 587, 523, 494,
    294, 440, 523, 587, 0, 523, 494, 440,
    330, 494, 587, 659, 784, 659, 587, 523,
    392, 523, 659, 784, 0, 659, 523, 392,
    370, 494, 587, 740, 659, 587, 494, 440,
    330, 440, 523, 659, 587, 523, 440, 392,
    294, 392, 494, 587, 523, 494, 392, 330,
    262, 330, 440, 523, 494, 440, 392, 330,
    247, 294, 392, 494, 440, 392, 330, 294,
    220, 262, 330, 440, 392, 330, 294, 262,
    196, 247, 294, 392, 0, 494, 440, 392,
    330, 294, 247, 220, 196, 220, 247, 294,
    392, 370, 330, 294, 247, 294, 330, 370,
    392, 494, 587, 784, 659, 587, 494, 392,
};
constexpr size_t kBootTuneLength = sizeof(kBootTuneFrequencies) / sizeof(kBootTuneFrequencies[0]);
constexpr uint16_t kMessageNotificationFrequencies[] = {622, 831, 698};
constexpr uint16_t kMessageNotificationDurations[] = {90, 90, 180};
constexpr uint32_t kMessageNotificationGapMs = 70;
constexpr size_t kMessageNotificationLength = sizeof(kMessageNotificationFrequencies) / sizeof(kMessageNotificationFrequencies[0]);
// Retain the tested scheduling code, but do not suppress messaging until the
// family explicitly decides to re-enable quiet hours.
constexpr bool kBlackoutEnabled = false;

// Let's Encrypt ISRG Root X1. Certificate validation also requires valid NTP time.
const char kRootCa[] PROGMEM = R"EOF(-----BEGIN CERTIFICATE-----
MIIFazCCA1OgAwIBAgIRAIIQz7DSQONZRGPgu2OCiwAwDQYJKoZIhvcNAQELBQAw
TzELMAkGA1UEBhMCVVMxKTAnBgNVBAoTIEludGVybmV0IFNlY3VyaXR5IFJlc2Vh
cmNoIEdyb3VwMRUwEwYDVQQDEwxJU1JHIFJvb3QgWDEwHhcNMTUwNjA0MTEwNDM4
WhcNMzUwNjA0MTEwNDM4WjBPMQswCQYDVQQGEwJVUzEpMCcGA1UEChMgSW50ZXJu
ZXQgU2VjdXJpdHkgUmVzZWFyY2ggR3JvdXAxFTATBgNVBAMTDElTUkcgUm9vdCBY
MTCCAiIwDQYJKoZIhvcNAQEBBQADggIPADCCAgoCggIBAK3oJHP0FDfzm54rVygc
h77ct984kIxuPOZXoHj3dcKi/vVqbvYATyjb3miGbESTtrFj/RQSa78f0uoxmyF+
0TM8ukj13Xnfs7j/EvEhmkvBioZxaUpmZmyPfjxwv60pIgbz5MDmgK7iS4+3mX6U
A5/TR5d8mUgjU+g4rk8Kb4Mu0UlXjIB0ttov0DiNewNwIRt18jA8+o+u3dpjq+sW
T8KOEUt+zwvo/7V3LvSye0rgTBIlDHCNAymg4VMk7BPZ7hm/ELNKjD+Jo2FR3qyH
B5T0Y3HsLuJvW5iB4YlcNHlsdu87kGJ55tukmi8mxdAQ4Q7e2RCOFvu396j3x+UC
B5iPNgiV5+I3lg02dZ77DnKxHZu8A/lJBdiB3QW0KtZB6awBdpUKD9jf1b0SHzUv
KBds0pjBqAlkd25HN7rOrFleaJ1/ctaJxQZBKT5ZPt0m9STJEadao0xAH0ahmbWn
OlFuhjuefXKnEgV4We0+UXgVCwOPjdAvBbI+e0ocS3MFEvzG6uBQE3xDk3SzynTn
jh8BCNAw1FtxNrQHusEwMFxIt4I7mKZ9YIqioymCzLq9gwQbooMDQaHWBfEbwrbw
qHyGO0aoSCqI3Haadr8faqU9GY/rOPNk3sgrDQoo//fb4hVC1CLQJ13hef4Y53CI
rU7m2Ys6xt0nUW7/vGT1M0NPAgMBAAGjQjBAMA4GA1UdDwEB/wQEAwIBBjAPBgNV
HRMBAf8EBTADAQH/MB0GA1UdDgQWBBR5tFnme7bl5AFzgAiIyBpY9umbbjANBgkq
hkiG9w0BAQsFAAOCAgEAVR9YqbyyqFDQDLHYGmkgJykIrGF1XIpu+ILlaS/V9lZL
ubhzEFnTIZd+50xx+7LSYK05qAvqFyFWhfFQDlnrzuBZ6brJFe+GnY+EgPbk6ZGQ
3BebYhtF8GaV0nxvwuo77x/Py9auJ/GpsMiu/X1+mvoiBOv/2X/qkSsisRcOj/KK
NFtY2PwByVS5uCbMiogziUwthDyC3+6WVwW6LLv3xLfHTjuCvjHIInNzktHCgKQ5
ORAzI4JMPJ+GslWYHb4phowim57iaztXOoJwTdwJx4nLCgdNbOhdjsnvzqvHu7Ur
TkXWStAmzOVyyghqpZXjFaH3pO3JLF+l+/+sKAIuvtd7u+Nxe5AW0wdeRlN8NwdC
jNPElpzVmbUq4JUagEiuTDkHzsxHpFKVK7q4+63SM1N95R1NbdWhscdCb+ZAJzVc
oyi3B43njTOQ5yOf+1CceWxG1bQVs5ZufpsMljq4Ui0/1lvh+wjChP4kqKOJ2qxq
4RgqsahDYVvTH9w7jXbyLeiNdd8XM2w9U/t7y0Ff/9yi0GE44Za4rF2LN9d11TPA
mRGunUHBcnWEvgJBQl9nJEiU0Zsnvgc/ubhPgXRR4Xq37Z0j4r7g1SgEEzwxA57d
emyPxgcYxn/eR44/KJ4EBs+lVDR3veyJm+kXQ99b21/+jh5Xos1AnX5iItreGCc=
-----END CERTIFICATE-----)EOF";

struct WifiProfile { String ssid; String password; };
struct ScannedNetwork { String ssid; int32_t rssi; bool open; };
struct ChatMessage {
  int64_t id = 0;
  String roomId;
  String clientId;
  String authorId;
  String authorName;
  String body;
  String state = "queued";
  int64_t createdAt = 0;
  bool queued = false;
  bool voice = false;
  int64_t replyToId = 0;
  String replyAuthor;
  String replyBody;
};

struct ChatLine {
  String text;
  String sender;
  uint32_t colour;
  bool mine;
  bool showSender;
  bool selected;
  int8_t mark;  // -1, or on the last line of a message of ours: see MessageMark.
  bool notice;  // A note from the device to its owner (postNotice): cyan, seen by nobody else.
};
// How far a message of ours has got, drawn at the right of its last line.
enum MessageMark : int8_t { MarkSending, MarkHeardNearby, MarkOnServer, MarkDelivered, MarkRead, MarkFailed };
struct ChatRoom { String id; String name; String groupId; String groupName; String defaultLanguage; int64_t latestMessageId; int64_t seenMessageId; };
enum class ChargeTrend : uint8_t { Waiting, Rising, Flat, Falling, Unstable };
struct ChargePlotPoint {
  uint32_t elapsedSeconds = 0;
  uint16_t filteredMv = 0;
  uint8_t estimatedPercent = 0;
  ChargeTrend trend = ChargeTrend::Waiting;
};
void applyEffectiveLanguage();
void stopMediaNow();
bool mediaOwnsRadio();
void setLocalOnlyMode(bool enabled);

uint32_t participantColour(const String &authorId, const String &authorName = "") {
  String identity = authorId + " " + authorName; identity.toLowerCase();
  if (identity.indexOf("albie") >= 0) return 0x7DD3FC;
  if (identity.indexOf("juju") >= 0 || identity.indexOf("julien") >= 0) return 0xFFAD5C;
  if (identity.indexOf("papa") >= 0 || identity.indexOf("jay") >= 0) return 0xA7F070;
  if (identity.indexOf("theo") >= 0 || identity.indexOf("théo") >= 0) return 0xC4A7FF;
  if (identity.indexOf("josee") >= 0 || identity.indexOf("josée") >= 0) return 0xFF8FB8;
  if (identity.indexOf("emman") >= 0) return 0x60E1E0;
  if (identity.indexOf("andrew") >= 0) return 0xF4D35E;
  if (identity.indexOf("naomie") >= 0) return 0xFF6B6B;
  return TFT_WHITE;
}

// Guards rooms and wifiProfiles, which the UI and network tasks share. A leaf: nothing else is
// taken while it is held.
SemaphoreHandle_t sharedListsMutex = nullptr;
struct ListsLock {
  ListsLock() { xSemaphoreTake(sharedListsMutex, portMAX_DELAY); }
  ~ListsLock() { xSemaphoreGive(sharedListsMutex); }
};

enum class ScreenMode { Chat, Menu, Rooms, Volume, Language, EmojiRecipes, Changelog, VoiceMessages, Walkie, Status, Networks, NetworkPassword, ChargingConfirm, Charging, FoxFinding, Home, Library, LibrarySearch, NowPlaying, Remote, System, Timer, Alarm, ScreenTime, Stopwatch, KeyHelp, Morning, Agenda, Brightness, Places, PlacePick, PlaceName };

Preferences preferences;
M5Canvas uiCanvas(&M5Cardputer.Display);
WebSocketsClient walkieSocket;
std::vector<WifiProfile> wifiProfiles;
std::vector<ScannedNetwork> scannedNetworks;
std::vector<ChatMessage> messages;
std::vector<ChatRoom> rooms;
SharedText<40> currentRoomId{kDefaultRoomId};
SharedText<40> currentRoomName{kDefaultRoomName};
// Retained clips stream to microSD. The small fallback keeps voice usable
// without a card while reserving heap for simultaneous HTTPS and WSS TLS.
std::array<int16_t, kVoiceFallbackSamples> voiceSamples{};
File voiceCaptureFile;
File localReplayFile;
std::deque<std::vector<int16_t>> incomingAudio;
std::array<std::vector<int16_t>, 2> playbackBuffers;
size_t playbackBufferIndex = 0;
SemaphoreHandle_t stateMutex;
String deviceToken;
String draft;
SharedText<32> networkStatus{"BOOT"};
SharedText<32> walkieStatus{"OFFLINE"};
SharedText<32> walkieSpeaker;
SharedText<33> currentSsid;
String selectedSsid;
String networkPassword;
frkb::Typist frenchTypist;  // The French layout's pending dead key, in chat.
int keyHelpPage = 0;
String voiceClientId;
ScreenMode screenMode = ScreenMode::Home;
bool sdReady = false;
bool renderDirty = true;
bool syncOverride = false;
bool timeKnown = false;
bool ntpAttempted = false;
bool timeSyncedByNtp = false;
bool initialSyncComplete = false;
volatile bool chatShrunk = false;
volatile bool networkTaskParked = false;
int64_t historyBeforeId = 0;
size_t historyHydratedCount = 0;
bool keyboardReady = false;
bool uiCanvasReady = false;
bool voiceRecording = false;
bool voiceClipReady = false;
bool voiceUploadPending = false;
bool retainCurrentVoice = false;
bool voiceLiveMode = false;
bool voiceUsesSd = false;
bool localReplayActive = false;
bool spacePttHeld = false;
uint32_t spaceReleaseStartedAt = 0;
bool walkieConnected = false;
bool walkieInitialized = false;
bool roomsInitialized = false;
bool walkieGranted = false;
bool audioPlaying = false;
volatile bool messageNotificationPending = false;
bool messageNotificationActive = false;
volatile bool manualWifiMode = false;
volatile bool radioOffWanted = false;
volatile bool radioIsOff = false;
// Sleep wants the radio off, whatever the players want: kept apart from radioOffWanted, which they set and clear.
volatile bool sleepRadioOff = false;
uint32_t lastCardMediaAt = 0;
constexpr uint32_t kRadioOffWaitMs = 4000;
constexpr uint8_t kListeningToneVolume = 36;
// The radio stays off across the gap between chapters and short pauses in use.
constexpr uint32_t kRadioBackAfterMs = 10000;
volatile int64_t voiceDownloadRequestedId = 0;
volatile bool voicePlaybackCancelled = false;
volatile bool voiceDownloadActive = false;
int64_t voicePlayingMessageId = 0;
int voiceInboxSelection = 0;
int menuSelection = 0;
int changelogSelection = 0;
int changelogLineOffset = 0;
int statusPage = 0;
volatile bool localOnlyMode = false;
volatile bool wifiResumeRequested = false;
int roomSelection = 0;
int networkSelection = 0;
uint8_t mediaLevel = kDefaultMediaLevel;    // 0..kMediaSteps
uint8_t systemLevel = kDefaultSystemLevel;  // 0..4
uint8_t alarmLevel = kDefaultAlarmLevel;    // kAlarmFloorLevel..4
int volumeRow = 2;                          // the VOLUME screen's row: 0 ALARM, 1 SYSTEM, 2 MEDIA
// Screen brightness (v0.68, Albie): five levels, set by hand. The lowest stays readable in the dark.
constexpr uint8_t kBrightnessValues[] = {20, 50, 100, 170, 255};
constexpr uint8_t kBrightnessLevels = sizeof(kBrightnessValues);
uint8_t brightnessLevel = kBrightnessLevels - 1;
uint8_t brightnessOpenedAt = kBrightnessLevels - 1;  // the level when the screen opened, for the log
String brightnessLogPending;                          // a change waiting for the card (see serviceBrightnessLog)
uint8_t userBrightness() { return kBrightnessValues[brightnessLevel]; }
uint8_t mediaChannelValue(uint8_t level) { return static_cast<uint8_t>((static_cast<uint16_t>(level) * 255 + kMediaSteps / 2) / kMediaSteps); }
uint8_t mediaValue() { return mediaChannelValue(mediaLevel); }
uint8_t systemValue() { return kVolumeValues[systemLevel]; }
// Media and voice messages: master at full, media's channel (1, the player's) at its level.
void applyMediaVolume(uint8_t value) {
  M5Cardputer.Speaker.setVolume(255); M5Cardputer.Speaker.setChannelVolume(1, value);
}
void applyVolumes() { applyMediaVolume(mediaValue()); }
// Tones on channel 0 at a given value, master at full.
void applyToneVolume(uint8_t value) {
  M5Cardputer.Speaker.setVolume(255); M5Cardputer.Speaker.setChannelVolume(0, value);
}
int64_t lastServerId = 0;
int64_t lastReceiptAt = 0;
int lastHttpStatus = 0;
SharedText<24> lastSyncError{"NONE"};
SharedText<64> lastSyncDetail;
SharedText<40> lastSyncErrorRoom;
int lastSyncErrorHttpStatus = 0;
size_t lastSyncResponseBytes = 0;
uint32_t lastSyncErrorHeap = 0;
uint32_t lastSyncErrorAt = 0;
bool lastSyncErrorInitial = false;

// The outbox (outbox.h): typed messages the server hasn't confirmed. Kept in NVS. Guarded by stateMutex.
std::vector<outbox::Entry> outboxEntries;
SharedText<40> chatNotice;            // One line over the composer, e.g. "OUTBOX FULL".
uint32_t chatNoticeAt = 0;

// How the last attempt to reach the server went, step by step, for STATUS and the header.
enum class ServerStage : uint8_t { Unknown, NoWifi, Dns, Tcp, Tls, Cert, Auth, Http, Ok };
volatile ServerStage serverStage = ServerStage::Unknown;
volatile int serverStageStatus = 0;       // HTTP status for Auth/Http.
SharedText<48> serverStageDetail;          // mbedTLS's words, "via pin", the DNS answer.
volatile uint32_t serverStageAt = 0;
volatile uint32_t serverOkAt = 0;          // millis() of the last answer from the server.
volatile bool tlsChainWorks = false;       // The last good connection passed the chain check.
volatile int8_t wifiRssi = 0;
constexpr uint32_t kOnlineFreshMs = 120000;

// Nearby (ESP-NOW) copies of typed messages, rebroadcast until a nearby device acknowledges.
struct NearbySend { String clientId; uint32_t firstAt; uint32_t nextAt; uint8_t tries; uint8_t heardBy; };
std::vector<NearbySend> nearbySends;       // Guarded by stateMutex.
std::vector<String> pendingNearbyAcks;     // Guarded by stateMutex.
volatile bool radioAwake = false;         // Modem sleep off; see applyRadioSleep().
constexpr uint8_t kNearbyTries = 7;        // At 0, 1, 2, 4, 8, 16 and 30 s.

// Walkie playback: ESP-NOW frames go through a jitter buffer; walkie-socket audio (in order, over
// TCP) through a plain FIFO that waits for a cushion before it plays.
voice::JitterBuffer nearbyJitter;          // Guarded by stateMutex.
std::deque<int16_t> socketAudio;           // Guarded by stateMutex.
bool socketAudioPlaying = false;
constexpr size_t kSocketCushionSamples = 1920;  // 240 ms: TLS over Wi-Fi arrives in bursts.
constexpr size_t kSocketAudioMax = 8000;        // 1 s; older audio is dropped beyond this.
constexpr size_t kPlayBlockSamples = 480;       // 60 ms handed to the speaker at a time.
voice::Agc micAgc;
voice::AdpcmState nearbyEncoder;
int16_t nearbyPending[voice::kFrameSamples];
size_t nearbyPendingCount = 0;
uint16_t nearbySequence = 0;
uint16_t nearbyTalk = 0;
std::vector<uint8_t> nearbyLastPacket;     // Sent again with the next frame: a lost packet gets a second chance.
int batteryLevel = -1;
int batteryVoltageMv = 0;
float batteryFilteredMv = 0.0f;
uint32_t lastBatterySampleAt = 0;
uint32_t lastBatteryAdjustAt = 0;
uint32_t lastBatteryPersistAt = 0;
uint32_t lastClockCheckAt = 0;
int lastClockMinute = -1;
int persistedBatteryLevel = -1;
uint32_t lastUserInputAt = 0;
std::array<int, kPowerTrendSamples> powerTrendVoltages{};
size_t powerTrendCount = 0;
bool externalPowerDetected = false;
volatile bool chargingModeActive = false;
bool chargingDimmed = false;
bool inputQuarantined = false;
bool espNowActive = false;
uint32_t chargeSessionStartedAt = 0;
uint32_t nextChargePlotAt = 0;
uint32_t chargeSessionId = 0;
int chargeLastLoggedPercent = -1;
ChargeTrend chargeTrend = ChargeTrend::Waiting;
std::array<ChargePlotPoint, kChargePlotCapacity> chargePlot{};
size_t chargePlotCount = 0;

enum class FoxState : uint8_t { Idle, Selecting, Requesting, Acquiring, Guiding, TargetActive, SignalLost };
struct FoxPeer {
  uint8_t mac[6]{};
  char id[6]{};
  char name[8]{};
  volatile int8_t rssi = -127;
  volatile uint32_t rssiAt = 0;
  uint32_t seenAt = 0;
};
struct __attribute__((packed)) FoxControl {
  char targetId[6]{};
  uint32_t sessionId = 0;
  uint8_t role = 0;
};
std::array<FoxPeer, supachat::fox::kMaxPeers> foxPeers{};
size_t foxPeerCount = 0;
int foxPeerSelection = 0;
FoxState foxState = FoxState::Idle;
uint32_t foxSessionId = 0;
uint32_t foxStartedAt = 0;
uint32_t foxLastPacketAt = 0;
uint32_t foxLastBeaconAt = 0;
uint32_t foxLastPlaceScanAt = 0;
char foxTargetId[6]{};
char foxTargetName[8]{};
uint8_t foxTargetMac[6]{};
volatile bool foxScanRequested = false;
volatile bool foxSendPlaceResult = false;
volatile bool foxAckRequested = false;
volatile bool foxEnterLocalOnlyRequested = false;
volatile bool foxRequestPlaceAfterScan = false;
volatile bool foxRestoreWifiRequested = false;
bool foxForcedLocalOnly = false;
uint32_t foxLastConsumedRssiAt = 0;
uint32_t foxPackInviteSession = 0;
uint32_t foxPackInviteAt = 0;
char foxPackInviteQuarryId[6]{};
char foxPackInviteQuarryName[8]{};
char foxPackInviteHunterName[8]{};
std::array<supachat::fox::PackEvidence, supachat::fox::kMaxPackHunters> foxPackEvidence{};
size_t foxPackEvidenceCount = 0;
uint32_t foxLastPackObservationAt = 0;
uint16_t foxPackSequence = 0;
bool foxJoinedPack = false;
supachat::fox::PlacePrint foxLocalPrint{};
supachat::fox::Match foxPlaceMatch{};
supachat::fox::RssiTrend foxRssiTrend;

void serviceMessageNotification();
// The clock apps: timer, alarm, screen time and stopwatch. They run from the loop, whatever is on the screen.
clockapps::Countdown timerCountdown;
uint16_t timerTyped = 0;
clockapps::ScreenTime screenTime;
clockapps::Alarms alarms;
clockapps::TimeEntry alarmTyped;  // The time being typed on the selected row.
// The alarm list's cursor: a row (an alarm, or the last row that adds one) and a column on it.
enum class AlarmColumn : uint8_t { Time, Weekdays, Weekends, Sound };
uint8_t alarmRow = 0;
AlarmColumn alarmColumn = AlarmColumn::Time;
uint32_t alarmBumpAt = 0;
clockapps::Stopwatch stopwatch;
// Set by SNTP when a time server has answered. The clock seeded from the build time is not good enough to ring by.
volatile bool clockFromNtp = false;
bool alarmRinging = false;
uint32_t ringStartedAt = 0;
uint32_t ringKeysFrom = 0;
uint32_t nextRingToneAt = 0;
uint8_t ringStep = 0;
clockapps::Warning bannerWarning = clockapps::Warning::None;
uint32_t bannerUntil = 0;
uint32_t lastAlarmCheckAt = 0;
// The listening apps' sleep timer, and the big clock HOME's apps give way to when no key is pressed.
clockapps::SleepTimer sleepTimer;
// Parents' devices have no school-night stop.
#if defined(SUPACHAT_DEVICE_PAPA) || defined(SUPACHAT_DEVICE_MAMA)
constexpr bool kSchoolNightRules = false;
#else
constexpr bool kSchoolNightRules = true;
#endif
int16_t schoolNightWarnedDay = -1;
uint32_t lastSchoolNightCheckAt = 0;
bool idleClockShown = false;
// Each alarm's song on the card (its path), or empty for the beeps.
String alarmSounds[clockapps::kMaxAlarms];
// A ringing alarm's song: started once the player's task and the radio's RAM are free, looped
// until the alarm stops; the beeps play until it does and take over if it can't.
enum class AlarmSong : uint8_t { None, Starting, Playing, Failed };
AlarmSong alarmSong = AlarmSong::None;
uint32_t alarmSongAt = 0;
bool alarmSongHeard = false;  // Once it has played, no beeps in the gap as it starts again.
constexpr uint32_t kAlarmSongStartMs = 12000;
// The alarm row whose song is being chosen from the card's music, or -1.
int8_t alarmSoundPick = -1;
uint8_t brightnessBeforeIdle = 255;
uint32_t lastToneAt = 0;
uint32_t lastRenderAt = 0;
uint32_t bootNonce = 0;
uint32_t clientSequence = 0;
size_t songPosition = 0;
size_t messageNotificationPosition = 0;
size_t historyOffset = 0;
int emojiRecipeSelection = 0;
int64_t replyToMessageId = 0;
String replyToAuthor;
String replyToBody;
size_t voiceSampleCount = 0;
size_t voiceCapturedTotal = 0;
int16_t voiceCaptureBlock[kVoiceCaptureBlock]{};
int16_t voiceDmaBlocks[3][kVoiceCaptureBlock]{};
size_t voiceDmaRecordIndex = 2;
size_t voiceDmaQueued = 0;
uint32_t voiceStartedAt = 0;
uint32_t lastEspNowBeaconAt = 0;
uint32_t nextMessageNotificationAt = 0;
volatile uint32_t lastNearbyAt = 0;

constexpr uint32_t kEspNowMagic = 0x53555041;
// Types 11 and 12 are new in v0.57. Older firmware decrypts and ignores them, and still sends type 3.
enum class EspNowType : uint8_t { Beacon = 1, Text = 2, Audio = 3, FoxBeacon = 4, FindStart = 5, FindAck = 6, PlacePrintRequest = 7, PlacePrintResult = 8, FindEnd = 9, PackObservation = 10, TextAck = 11, AudioAdpcm = 12 };
struct __attribute__((packed)) EspNowPacket {
  uint32_t magic;
  uint8_t type;
  uint16_t sequence;
  char senderId[6];
  char senderName[8];
  char roomId[9];
  char clientId[48];
  uint16_t payloadLength;
  uint8_t nonce[12];
  uint8_t tag[16];
  uint8_t payload[142];
};
static_assert(sizeof(EspNowPacket) <= ESP_NOW_MAX_DATA_LEN, "ESP-NOW packet exceeds transport limit");
uint16_t espNowSequence = 0;
String walkieHeaders;
uint8_t meshKey[32]{};
bool meshReady = false;
uint8_t recentMeshNonces[32][12]{};
size_t recentMeshNonceCount = 0;
size_t recentMeshNoncePosition = 0;

bool acceptMeshNonce(const uint8_t *nonce) {
  for (size_t index = 0; index < recentMeshNonceCount; index++) {
    if (memcmp(recentMeshNonces[index], nonce, 12) == 0) return false;
  }
  memcpy(recentMeshNonces[recentMeshNoncePosition], nonce, 12);
  recentMeshNoncePosition = (recentMeshNoncePosition + 1) % 32;
  recentMeshNonceCount = std::min<size_t>(recentMeshNonceCount + 1, 32);
  return true;
}

bool decodeHexKey(const String &hex, uint8_t *output, size_t length) {
  if (hex.length() != length * 2) return false;
  for (size_t index = 0; index < length; index++) {
    char pair[3] = {hex[index * 2], hex[index * 2 + 1], 0}; char *end = nullptr;
    const long value = strtol(pair, &end, 16); if (!end || *end) return false; output[index] = value;
  }
  return true;
}

bool encryptMeshPacket(EspNowPacket &packet, const uint8_t *plain, size_t length) {
  if (!meshReady || length > sizeof(packet.payload)) return false;
  packet.payloadLength = length; esp_fill_random(packet.nonce, sizeof(packet.nonce));
  mbedtls_gcm_context context; mbedtls_gcm_init(&context);
  if (mbedtls_gcm_setkey(&context, MBEDTLS_CIPHER_ID_AES, meshKey, 256)) { mbedtls_gcm_free(&context); return false; }
  const int result = mbedtls_gcm_crypt_and_tag(&context, MBEDTLS_GCM_ENCRYPT, length, packet.nonce, sizeof(packet.nonce),
      reinterpret_cast<uint8_t *>(&packet), offsetof(EspNowPacket, nonce), plain, packet.payload, sizeof(packet.tag), packet.tag);
  mbedtls_gcm_free(&context); return result == 0;
}

bool decryptMeshPacket(const EspNowPacket &packet, std::vector<uint8_t> &plain) {
  if (!meshReady || packet.payloadLength > sizeof(packet.payload)) return false;
  plain.resize(packet.payloadLength); mbedtls_gcm_context context; mbedtls_gcm_init(&context);
  if (mbedtls_gcm_setkey(&context, MBEDTLS_CIPHER_ID_AES, meshKey, 256)) { mbedtls_gcm_free(&context); return false; }
  const int result = mbedtls_gcm_auth_decrypt(&context, packet.payloadLength, packet.nonce, sizeof(packet.nonce),
      reinterpret_cast<const uint8_t *>(&packet), offsetof(EspNowPacket, nonce), packet.tag, sizeof(packet.tag), packet.payload, plain.data());
  mbedtls_gcm_free(&context); return result == 0;
}

FoxPeer *findFoxPeerByMac(const uint8_t *mac) {
  for (size_t index = 0; index < foxPeerCount; ++index)
    if (memcmp(foxPeers[index].mac, mac, 6) == 0) return &foxPeers[index];
  return nullptr;
}

FoxPeer *rememberFoxPeer(const uint8_t *mac, const char *id, const char *name) {
  FoxPeer *peer = findFoxPeerByMac(mac);
  if (!peer && foxPeerCount < foxPeers.size()) {
    peer = &foxPeers[foxPeerCount++];
    memcpy(peer->mac, mac, 6);
  }
  if (!peer) return nullptr;
  memset(peer->id, 0, sizeof(peer->id)); memset(peer->name, 0, sizeof(peer->name));
  strncpy(peer->id, id, sizeof(peer->id) - 1);
  strncpy(peer->name, name, sizeof(peer->name) - 1);
  peer->seenAt = millis();
  return peer;
}

void onFoxPromiscuousPacket(void *buffer, wifi_promiscuous_pkt_type_t type) {
  if (type != WIFI_PKT_MGMT || !buffer) return;
  const auto *packet = static_cast<const wifi_promiscuous_pkt_t *>(buffer);
  if (packet->rx_ctrl.sig_len < 24) return;
  const uint8_t *frame = packet->payload;
  if ((frame[0] & 0xfc) != 0xd0) return;  // ESP-NOW uses vendor-specific action frames.
  const uint8_t *source = frame + 10;
  FoxPeer *peer = findFoxPeerByMac(source);
  if (!peer) return;
  peer->rssi = packet->rx_ctrl.rssi;
  peer->rssiAt = millis();
}

bool sendFoxPacket(EspNowType type, const void *payload, size_t length) {
  if (!espNowActive || !meshReady || length > 142) return false;
  static const uint8_t broadcast[] = {0xff,0xff,0xff,0xff,0xff,0xff};
  EspNowPacket packet{};
  packet.magic = kEspNowMagic; packet.type = static_cast<uint8_t>(type); packet.sequence = ++espNowSequence;
  strncpy(packet.senderId, kDeviceId, sizeof(packet.senderId) - 1);
  strncpy(packet.senderName, kDeviceName, sizeof(packet.senderName) - 1);
  currentRoomId.copyTo(packet.roomId, sizeof(packet.roomId));
  if (!encryptMeshPacket(packet, static_cast<const uint8_t *>(payload), length)) return false;
  return esp_now_send(broadcast, reinterpret_cast<uint8_t *>(&packet), offsetof(EspNowPacket, payload) + packet.payloadLength) == ESP_OK;
}

void sendFoxControl(EspNowType type) {
  FoxControl control{};
  strncpy(control.targetId, foxTargetId, sizeof(control.targetId) - 1);
  control.sessionId = foxSessionId;
  control.role = foxState == FoxState::TargetActive ? 1 : 0;
  sendFoxPacket(type, &control, sizeof(control));
}

FoxPeer *findFoxPeerById(const char *id) {
  for (size_t index = 0; index < foxPeerCount; ++index) if (strncmp(foxPeers[index].id, id, sizeof(foxPeers[index].id)) == 0) return &foxPeers[index];
  return nullptr;
}

void recordPackEvidence(const char *hunterId, const supachat::fox::PackObservation &observation) {
  supachat::fox::PackEvidence *evidence = nullptr;
  for (size_t index = 0; index < foxPackEvidenceCount; ++index)
    if (strncmp(foxPackEvidence[index].hunterId, hunterId, sizeof(foxPackEvidence[index].hunterId)) == 0) evidence = &foxPackEvidence[index];
  if (!evidence && foxPackEvidenceCount < foxPackEvidence.size()) evidence = &foxPackEvidence[foxPackEvidenceCount++];
  if (!evidence) return;
  memset(evidence->hunterId, 0, sizeof(evidence->hunterId)); strncpy(evidence->hunterId, hunterId, sizeof(evidence->hunterId) - 1);
  evidence->directRssi = observation.directRssi; evidence->trendDelta = observation.trendDelta;
  evidence->placeSimilarity = observation.placeSimilarity; evidence->placeConfidence = observation.placeConfidence; evidence->receivedAt = millis();
}

void sendPackObservation() {
  if (foxState != FoxState::Guiding && foxState != FoxState::Acquiring && foxState != FoxState::SignalLost) return;
  supachat::fox::PackObservation observation{}; observation.sessionId = foxSessionId;
  strncpy(observation.quarryId, foxTargetId, sizeof(observation.quarryId) - 1);
  observation.directRssi = static_cast<int8_t>(foxRssiTrend.average()); observation.trendDelta = static_cast<int8_t>(foxRssiTrend.delta());
  observation.placeSimilarity = foxPlaceMatch.similarity; observation.placeConfidence = foxPlaceMatch.confidence;
  observation.placeOverlap = foxPlaceMatch.overlap; observation.sequence = ++foxPackSequence;
  sendFoxPacket(EspNowType::PackObservation, &observation, sizeof(observation));
  recordPackEvidence(kDeviceId, observation);
}

void joinPackHunt() {
  if (!foxPackInviteSession || millis() - foxPackInviteAt > supachat::fox::kPeerFreshMs) return;
  FoxPeer *quarry = findFoxPeerById(foxPackInviteQuarryId); if (!quarry) return;
  strncpy(foxTargetId, quarry->id, sizeof(foxTargetId) - 1); strncpy(foxTargetName, quarry->name, sizeof(foxTargetName) - 1);
  memcpy(foxTargetMac, quarry->mac, 6); foxSessionId = foxPackInviteSession; foxStartedAt = millis(); foxLastPacketAt = millis();
  foxJoinedPack = true; foxState = FoxState::Acquiring; foxRssiTrend.reset(); foxPackEvidenceCount = 0;
  if (!localOnlyMode) { foxForcedLocalOnly = true; setLocalOnlyMode(true); }
  foxScanRequested = true; foxRequestPlaceAfterScan = true; renderDirty = true;
}

void stopFoxFinding(bool notifyPeer = true) {
  if (notifyPeer && foxState != FoxState::Idle && foxState != FoxState::Selecting) sendFoxControl(EspNowType::FindEnd);
  foxState = FoxState::Idle; foxSessionId = 0; foxStartedAt = 0; foxLastPacketAt = 0;
  foxScanRequested = false; foxSendPlaceResult = false; foxPlaceMatch = {};
  foxRssiTrend.reset(); foxLastConsumedRssiAt = 0;
  foxPackEvidenceCount = 0; foxJoinedPack = false;
  memset(foxTargetId, 0, sizeof(foxTargetId)); memset(foxTargetName, 0, sizeof(foxTargetName));
  if (foxForcedLocalOnly) { foxForcedLocalOnly = false; foxRestoreWifiRequested = true; }
}

void beginFoxFinding() {
  if (!foxPeerCount) { foxState = FoxState::Selecting; renderDirty = true; return; }
  foxPeerSelection = std::max(0, std::min(foxPeerSelection, static_cast<int>(foxPeerCount) - 1));
  const FoxPeer &peer = foxPeers[foxPeerSelection];
  strncpy(foxTargetId, peer.id, sizeof(foxTargetId) - 1);
  strncpy(foxTargetName, peer.name, sizeof(foxTargetName) - 1);
  memcpy(foxTargetMac, peer.mac, 6);
  foxSessionId = esp_random(); foxStartedAt = millis(); foxLastPacketAt = millis(); foxState = FoxState::Requesting;
  foxRssiTrend.reset(); foxLastConsumedRssiAt = 0;
  foxPackEvidenceCount = 0; foxJoinedPack = false;
  if (!localOnlyMode) { foxForcedLocalOnly = true; setLocalOnlyMode(true); }
  sendFoxControl(EspNowType::FindStart); renderDirty = true;
}

void drawBootSplash() {
  auto &display = M5Cardputer.Display;
  const bool previousSwapBytes = display.getSwapBytes();
  display.setSwapBytes(true);
  display.pushImage(0, 0, kSupaChatSplashWidth, kSupaChatSplashHeight,
                    kSupaChatSplash);
  display.setSwapBytes(previousSwapBytes);
  display.setFont(&fonts::Font0); display.setTextSize(1);
  display.setTextColor(TFT_LIGHTGREY, TFT_BLACK); display.setCursor(4, 125);
  display.print(kFirmwareVersion);
}

// The splash's status line, so that a wait is explained.
void drawBootStatus(os::Boot phase) {
  auto &display = M5Cardputer.Display;
  display.setFont(&fonts::Font0); display.setTextSize(1); display.setTextColor(TFT_WHITE, TFT_BLACK);
  display.fillRect(60, 125, 180, 10, TFT_BLACK); display.setCursor(64, 125); display.print(os::bootText(phase));
}

// After the start: "PRESS A KEY" under the result, then the first key (or G0) goes on and does nothing else.
void awaitBootKey() {
  auto &display = M5Cardputer.Display;
  display.setFont(&fonts::Font0); display.setTextSize(1); display.setTextColor(TFT_DARKGREY, TFT_BLACK);
  display.fillRect(60, 115, 180, 10, TFT_BLACK); display.setCursor(64, 115); display.print(uiText("PRESS A KEY", "APPUIE UNE TOUCHE"));
  for (;;) {
    M5Cardputer.update();
    if (M5Cardputer.Keyboard.isPressed() || M5Cardputer.BtnA.isPressed()) break;
    delay(10);
  }
  // The key that went on is let go before the apps see keys, so it doesn't also act on HOME.
  while (M5Cardputer.Keyboard.isPressed() || M5Cardputer.BtnA.isPressed()) { M5Cardputer.update(); delay(10); }
}

void showBootSplash() {
  applyVolumes();
  size_t step = 0;
  const uint32_t bootStarted = millis();
  os::Boot shownPhase = os::Boot::Joining;
  drawBootStatus(shownPhase);
  for (;;) {
    // Control comes when chat's first sync has settled, or when it can't proceed.
    if (os::boot() != shownPhase) { shownPhase = os::boot(); drawBootStatus(shownPhase); }
    // Done (READY, or the step it stopped at): the splash stays, saying so, until a key (Jay, 2026-11-22: it
    // used to leave on its own, so nobody saw how the start went).
    if (os::bootSettled() || millis() - bootStarted >= os::kBootMaxMs) {
      if (!os::bootSettled()) os::setBoot(os::Boot::TimedOut);
      M5Cardputer.Speaker.stop();
      drawBootStatus(os::boot());
      awaitBootKey();
      return;
    }
    const size_t noteIndex = step % kBootTuneLength;
    if (kBootTuneFrequencies[noteIndex] > 0) {
      applyToneVolume(systemValue());
      M5Cardputer.Speaker.tone(kBootTuneFrequencies[noteIndex], kBootTuneNoteMs, 0, true);
    }
    // Schedule from the time this note was actually submitted. A cumulative
    // deadline causes overdue notes to fire back-to-back after a device stall.
    const uint32_t target = millis() + kBootTuneStepMs;
    while (static_cast<int32_t>(target - millis()) > 0) {
      M5Cardputer.update();
      if (M5Cardputer.Keyboard.isPressed() || M5Cardputer.BtnA.isPressed()) {
        // A skip: chat keeps syncing, in the background and under its budget.
        os::setBoot(os::Boot::Skipped); M5Cardputer.Speaker.stop(); return;
      }
      delay(10);
    }
    step++;
  }
}

String cleanField(String value) {
  value.replace("\t", " "); value.replace("\r", " "); value.replace("\n", " ");
  return value;
}

String jsonEscape(const String &value) {
  String result; result.reserve(value.length() + 8);
  for (const char character : value) {
    if (character == '\\' || character == '"') { result += '\\'; result += character; }
    else if (character == '\n') result += "\\n";
    else if (character == '\r') result += "\\r";
    else if (static_cast<uint8_t>(character) >= 0x20) result += character;
  }
  return result;
}

// Keeps the newest messages in RAM. Unsent ones of this device's are never dropped here: until
// v0.57 forty newer messages pushed an unsent one off the list, and it was gone.
void trimHistory() {
  for (auto item = messages.begin(); messages.size() > kRamMessageLimit && item != messages.end();) {
    if (item->queued) ++item; else item = messages.erase(item);
  }
}

// --- The outbox: NVS copy, and keeping chat's list in step with it. Callers hold stateMutex. ---
void saveOutboxLocked() {
  std::vector<outbox::Entry> copy = outboxEntries;
  const std::string text = outbox::serialize(copy);
  preferences.begin("supachat", false);
  if (text.empty()) preferences.remove("outbox"); else preferences.putString("outbox", text.c_str());
  preferences.end();
}

void loadOutboxLocked() {
  preferences.begin("supachat", true);
  const String text = preferences.getString("outbox", "");
  preferences.end();
  outboxEntries = outbox::parse(std::string(text.c_str()));
}

outbox::Entry *findOutboxLocked(const String &clientId) {
  for (auto &entry : outboxEntries) if (clientId == entry.clientId.c_str()) return &entry;
  return nullptr;
}

String outboxStateName(const outbox::Entry &entry) { return entry.state == outbox::State::Failed ? "failed" : "queued"; }

// After a room's history loads: unsent messages from the card that the outbox doesn't know (sent
// from firmware before v0.57, or the card was swapped) join the outbox, and outbox messages the
// card lacks (no card, or a write that failed) join the list.
void reconcileOutboxLocked() {
  bool changed = false;
  const String roomId = currentRoomId.get();
  for (auto &message : messages) {
    if (!message.queued || message.authorId != kDeviceId || message.body.isEmpty()) continue;
    if (outbox::Entry *entry = findOutboxLocked(message.clientId)) { message.state = outboxStateName(*entry); continue; }
    if (outboxEntries.size() >= outbox::kMaxEntries) continue;
    outbox::Entry entry; entry.clientId = message.clientId.c_str(); entry.roomId = roomId.c_str(); entry.body = message.body.c_str();
    entry.replyToId = message.replyToId; entry.createdAt = message.createdAt;
    outboxEntries.push_back(entry); message.state = "queued"; changed = true;
  }
  for (const auto &entry : outboxEntries) {
    if (roomId != entry.roomId.c_str()) continue;
    const String clientId = entry.clientId.c_str();
    if (std::any_of(messages.begin(), messages.end(), [&](const ChatMessage &m) { return m.clientId == clientId; })) continue;
    ChatMessage message; message.roomId = roomId; message.clientId = clientId; message.authorId = kDeviceId; message.authorName = kDeviceName;
    message.body = entry.body.c_str(); message.createdAt = entry.createdAt; message.queued = true; message.replyToId = entry.replyToId;
    message.state = outboxStateName(entry);
    messages.push_back(message);
  }
  if (changed) saveOutboxLocked();
}

void setMessageStateLocked(const String &clientId, const String &state) {
  for (auto &message : messages) {
    if (message.clientId != clientId || (state == "queued" && message.state == "heard")) continue;
    message.state = state; renderDirty = true;
  }
}

String roomHistoryPath(const String &roomId, bool temporary = false) {
  String safe;
  for (const char character : roomId) if (isalnum(static_cast<unsigned char>(character)) || character == '-') safe += character;
  if (safe.isEmpty()) safe = "unknown";
  return "/supachat-" + safe + ".tsv" + (temporary ? ".tmp" : "");
}

void saveHistoryLocked() {
  if (!sdReady) return;
  const String path = roomHistoryPath(currentRoomId);
  const String temporaryPath = roomHistoryPath(currentRoomId, true);
  File file = SD.open(temporaryPath, FILE_WRITE);
  if (!file) return;
  bool complete = true;
  for (const auto &message : messages) {
    complete = file.printf("%lld\t%s\t%s\t%s\t%s\t%lld\t%d\n", message.id, cleanField(message.clientId).c_str(),
                cleanField(message.authorId).c_str(), cleanField(message.authorName).c_str(), cleanField(message.body).c_str(),
                message.createdAt, message.queued ? 1 : 0) > 0 && complete;
  }
  file.close();
  if (!complete) { SD.remove(temporaryPath); return; }  // The card is full: keep what was saved.
  SD.remove(path);
  SD.rename(temporaryPath, path);
}

// A note from the device to its owner, in the chat they're looking at: "new songs on your card", and
// whatever comes next. It's kept on the card with the room's history like any message, never sent,
// never synced, and nobody else sees it. Its author is kNoticeAuthor; chat draws it cyan, named in magenta.
void postNotice(const String &body) {
  if (!stateMutex) return;
  ChatMessage message;
  message.roomId = currentRoomId.get(); message.clientId = "notice-" + String(millis()) + "-" + String(esp_random() & 0xffff, HEX);
  message.authorId = kNoticeAuthor; message.authorName = "KIDPUTER"; message.body = body; message.state = "local";
  time_t now = time(nullptr); message.createdAt = static_cast<int64_t>(now) * 1000;
  xSemaphoreTake(stateMutex, portMAX_DELAY);
  messages.push_back(message); trimHistory(); saveHistoryLocked();
  xSemaphoreGive(stateMutex);
  messageNotificationPending = true; renderDirty = true;
}

void loadHistoryFile();
void loadHistory() { loadHistoryFile(); reconcileOutboxLocked(); }
void loadHistoryFile() {
  if (!sdReady) return;
  String path = roomHistoryPath(currentRoomId);
  // Power lost between the save's remove and rename leaves only the new copy, which is whole.
  if (!SD.exists(path) && SD.exists(roomHistoryPath(currentRoomId, true))) path = roomHistoryPath(currentRoomId, true);
  if (!SD.exists(path) && currentRoomId == "family" && SD.exists("/supachat-messages.tsv")) path = "/supachat-messages.tsv";
  File file = SD.open(path, FILE_READ);
  if (!file) return;
  while (file.available()) {
    String line = file.readStringUntil('\n');
    std::vector<String> fields;
    int start = 0;
    for (int index = 0; index <= line.length(); index++) {
      if (index == line.length() || line[index] == '\t') { fields.push_back(line.substring(start, index)); start = index + 1; }
    }
    if (fields.size() < 7) continue;
    ChatMessage message;
    message.roomId = currentRoomId; message.id = strtoll(fields[0].c_str(), nullptr, 10); message.clientId = fields[1]; message.authorId = fields[2];
    message.authorName = fields[3]; message.body = fields[4]; message.createdAt = strtoll(fields[5].c_str(), nullptr, 10);
    message.queued = fields[6].toInt() == 1; message.state = message.queued ? "queued" : "saved";
    messages.push_back(message); lastServerId = std::max(lastServerId, message.id);
  }
  file.close(); trimHistory();
}

void loadConfiguration() {
  preferences.begin("supachat", false);
  deviceToken = preferences.getString("device_token", "");
  languageOverride = preferences.getString("language", "auto");
  if (languageOverride != "auto" && languageOverride != "en" && languageOverride != "fr") languageOverride = "auto";
  frenchUi = languageOverride == "fr" || (languageOverride == "auto" && kBuildFrenchDefault);
  meshReady = decodeHexKey(preferences.getString("mesh_key", ""), meshKey, sizeof(meshKey));
  // "volume" is the single 5-step setting before v0.67; it is read once, to start the three volumes.
  uint8_t oldVolume = std::min<uint8_t>(preferences.getUChar("volume", kDefaultSystemLevel), 4);
  // Older installs commonly persisted MAX as their effective default. Migrate
  // that once so updated devices start at HIGH without overriding later choices.
  if (!preferences.getBool("high_default", false)) {
    if (oldVolume == 4) {
      oldVolume = kDefaultSystemLevel;
      preferences.putUChar("volume", oldVolume);
    }
    preferences.putBool("high_default", true);
  }
  if (!preferences.isKey("vol_media")) {
    // The old steps were 0, 64, 128, 192, 255: five media steps each, so LOW is 5/20 and HIGH 15/20.
    preferences.putUChar("vol_media", oldVolume * (kMediaSteps / 4));
    preferences.putUChar("vol_system", oldVolume);
    // The alarm already started at MEDIUM at least.
    preferences.putUChar("vol_alarm", std::max<uint8_t>(oldVolume, kDefaultAlarmLevel));
    Serial.printf("VOLUME from the old setting %u\n", oldVolume);
  }
  mediaLevel = std::min<uint8_t>(preferences.getUChar("vol_media", kDefaultMediaLevel), kMediaSteps);
  systemLevel = std::min<uint8_t>(preferences.getUChar("vol_system", kDefaultSystemLevel), 4);
  alarmLevel = std::max<uint8_t>(kAlarmFloorLevel, std::min<uint8_t>(preferences.getUChar("vol_alarm", kDefaultAlarmLevel), 4));
  brightnessLevel = std::min<uint8_t>(preferences.getUChar("bright", kBrightnessLevels - 1), kBrightnessLevels - 1);
  persistedBatteryLevel = preferences.getInt("battery_soc", -1);
  lyricsWanted = preferences.getBool("lyrics", false);
  shuffleOn = preferences.getBool("play_mix", false);
  repeatMode = static_cast<Repeat>(std::min<uint8_t>(preferences.getUChar("play_rep", 0), 2));
  if (persistedBatteryLevel < 0 || persistedBatteryLevel > 100) persistedBatteryLevel = -1;
  const int count = preferences.getUChar("wifi_count", 0);
  for (int index = 0; index < count && index < 12; index++) {
    const String ssid = preferences.getString(("ssid" + String(index)).c_str(), "");
    const String psk = preferences.getString(("psk" + String(index)).c_str(), "");
    if (!ssid.isEmpty()) wifiProfiles.push_back({ssid, psk});
  }
  uint8_t packedAlarms[clockapps::Alarms::kPackedBytes];
  const size_t packedLength = preferences.getBytesLength("alarms");
  if (packedLength && packedLength <= sizeof(packedAlarms)) {
    preferences.getBytes("alarms", packedAlarms, packedLength);
    alarms.unpack(packedAlarms, static_cast<int>(packedLength));
  } else if (preferences.isKey("alarm_h") && alarms.add()) {
    // v0.56 and v0.57 had one alarm with a repeat: Monday to Friday, every day, or once (now off).
    clockapps::AlarmEntry &entry = alarms.entries[0];
    entry.hour = std::min<uint8_t>(preferences.getUChar("alarm_h", 7), 23);
    entry.minute = std::min<uint8_t>(preferences.getUChar("alarm_m", 0), 59);
    const uint8_t repeat = preferences.getUChar("alarm_rep", 0), on = preferences.getBool("alarm_on", false);
    entry.weekdays = on && (repeat & 0x3E);
    entry.weekends = on && (repeat & 0x41);
  }
  for (int index = 0; index < alarms.count; index++) alarmSounds[index] = preferences.getString(("alarm_snd" + String(index)).c_str(), "");
  timerCountdown.set(std::min<uint32_t>(preferences.getUInt("timer_ms", 5 * 60000u), (99 * 60 + 59) * 1000u));
  screenTime.countdown.set(std::min<uint32_t>(preferences.getUInt("screen_ms", 30 * 60000u), 120 * 60000u));
  preferences.end();
}

void saveClockSettings() {
  preferences.begin("supachat", false);
  uint8_t packedAlarms[clockapps::Alarms::kPackedBytes];
  preferences.putBytes("alarms", packedAlarms, alarms.pack(packedAlarms));
  for (int index = 0; index < clockapps::kMaxAlarms; index++) {
    const String key = "alarm_snd" + String(index);
    if (index < alarms.count && alarmSounds[index].length()) preferences.putString(key.c_str(), alarmSounds[index]);
    else if (preferences.isKey(key.c_str())) preferences.remove(key.c_str());
  }
  preferences.putUInt("timer_ms", timerCountdown.durationMs); preferences.putUInt("screen_ms", screenTime.countdown.durationMs);
  preferences.end();
}

void saveVolume() {
  preferences.begin("supachat", false);
  preferences.putUChar("vol_media", mediaLevel);
  preferences.putUChar("vol_system", systemLevel);
  preferences.putUChar("vol_alarm", alarmLevel);
  preferences.putUChar("bright", brightnessLevel);
  preferences.end();
  applyVolumes();
}

int64_t clockNowS();
// ---- Places (v0.68; firmware/src/apps/system/places.h) ----
// Names, parents and print counts in NVS namespace "places" as one blob ("list"); each print in its own
// blob ("p<slot>_<n>"), read only when a scan is judged, so the prints cost no RAM.
places::Place placeList[places::kMaxPlaces];
volatile bool placesSaved = false;     // any place: the network task scans for recognition only then
int herePlace = -1, hereSub = -1;      // where the last judged scan was
bool placeJudged = false;              // a scan has been judged since boot
// The network task scans (it owns the radio); the loop judges. placeScan is written under stateMutex.
constexpr uint32_t kPlaceScanMs = 5 * 60000u;
volatile bool placeScanWanted = false;
volatile uint32_t placeScanSeq = 0;
uint32_t placeScanJudged = 0;
uint32_t lastPlaceScanAt = 0;
places::Print placeScan;
int placeScanNetworks = 0;             // access points the last scan saw, before trimming
// The PLACES screens.
int placesRow = 0;                     // 0 SAVE THIS PLACE, 1 ADD TO A PLACE
int placePickRow = 0;
bool placeDeleteAsked = false;
int placeParent = -1;                  // the name being typed: a new place (-1) or a part of this one
String placeName;
bool placeSaveWaiting = false;         // Enter came before the scan: save when it arrives
uint32_t placeScanAskedSeq = 0;        // the scan the name screen waits for is the one after this
uint32_t placeScanAskedAt = 0;
String placeNotice;
bool placeNoticeGood = false;

struct PlaceRecord { char name[places::kNameBytes]; int8_t parent; uint8_t prints; };

void savePlaceList() {
  PlaceRecord records[places::kMaxPlaces];
  for (int i = 0; i < places::kMaxPlaces; i++) {
    memcpy(records[i].name, placeList[i].name, places::kNameBytes);
    records[i].parent = placeList[i].parent; records[i].prints = placeList[i].prints;
  }
  Preferences store;
  if (!store.begin("places", false)) return;
  store.putBytes("list", records, sizeof(records));
  store.end();
  bool any = false;
  for (const auto &place : placeList) any = any || place.used();
  placesSaved = any;
}

void loadPlaces() {
  PlaceRecord records[places::kMaxPlaces];
  Preferences store;
  if (!store.begin("places", true)) return;
  const size_t got = store.getBytesLength("list") == sizeof(records) ? store.getBytes("list", records, sizeof(records)) : 0;
  store.end();
  if (got != sizeof(records)) return;
  bool any = false;
  for (int i = 0; i < places::kMaxPlaces; i++) {
    memcpy(placeList[i].name, records[i].name, places::kNameBytes);
    placeList[i].name[places::kNameBytes - 1] = 0;
    placeList[i].parent = records[i].parent; placeList[i].prints = std::min<uint8_t>(records[i].prints, places::kMaxPrints);
    any = any || placeList[i].used();
  }
  placesSaved = any;
}

String printKey(int slot, int which) { return "p" + String(slot) + "_" + String(which); }

bool readPlacePrint(int slot, int which, places::Print &out) {
  Preferences store;
  if (!store.begin("places", true)) return false;
  const String key = printKey(slot, which);
  const bool ok = store.getBytesLength(key.c_str()) == sizeof(out) && store.getBytes(key.c_str(), &out, sizeof(out)) == sizeof(out);
  store.end();
  return ok;
}

void writePlacePrint(int slot, int which, const places::Print &print) {
  Preferences store;
  if (!store.begin("places", false)) return;
  store.putBytes(printKey(slot, which).c_str(), &print, sizeof(print));
  store.end();
}

// A place and its sub-places, with their prints.
void deletePlace(int slot) {
  if (slot < 0 || slot >= places::kMaxPlaces || !placeList[slot].used()) return;
  Preferences store;
  for (int i = 0; i < places::kMaxPlaces; i++) {
    if (i != slot && placeList[i].parent != slot) continue;
    if (!placeList[i].used()) continue;
    if (store.begin("places", false)) { for (int w = 0; w < places::kMaxPrints; w++) store.remove(printKey(i, w).c_str()); store.end(); }
    Serial.printf("PLACES deleted %s\n", placeList[i].name);
    placeList[i] = places::Place();
    if (herePlace == i) herePlace = -1;
    if (hereSub == i) hereSub = -1;
  }
  savePlaceList();
}

String placeText(int place, int sub) {
  if (place < 0) return "";
  String text = placeList[place].name;
  if (sub >= 0) { text += " / "; text += placeList[sub].name; }
  return text;
}

// Network task: a scan when a screen asks for one, and every kPlaceScanMs once any place is saved. The
// radio is on here (the caller checked); not connected, the channel ESP-NOW uses is put back after.
void servicePlaceScan() {
  const bool wanted = placeScanWanted;
  if (!wanted && !(placesSaved && millis() - lastPlaceScanAt >= kPlaceScanMs)) return;
  lastPlaceScanAt = millis();
  uint8_t primary = kEspNowFallbackChannel; wifi_second_chan_t secondary = WIFI_SECOND_CHAN_NONE;
  esp_wifi_get_channel(&primary, &secondary);
  int count = WiFi.scanNetworks(false, true, false, 120);
  places::ScanBuilder builder;
  for (int index = 0; index < count; index++) {
    const uint8_t *bssid = WiFi.BSSID(index);
    if (bssid) builder.add(bssid, WiFi.RSSI(index), WiFi.SSID(index).c_str());
  }
  WiFi.scanDelete();
  if (WiFi.status() != WL_CONNECTED) esp_wifi_set_channel(primary, secondary);
  xSemaphoreTake(stateMutex, portMAX_DELAY);
  placeScan = builder.print; placeScanNetworks = std::max(0, count); placeScanSeq = placeScanSeq + 1;
  xSemaphoreGive(stateMutex);
  if (wanted) placeScanWanted = false;
  Serial.printf("PLACES scan: %d networks, %u kept\n", std::max(0, count), builder.print.count);
}

// Loop: judges a new scan. Returns true when there was one.
bool judgePlaceScan() {
  if (placeScanSeq == placeScanJudged) return false;
  places::Print scan;
  xSemaphoreTake(stateMutex, portMAX_DELAY);
  scan = placeScan; placeScanJudged = placeScanSeq;
  xSemaphoreGive(stateMutex);
  const places::Where where = places::recognise(placeList, scan, herePlace, readPlacePrint);
  if (where.place != herePlace || where.sub != hereSub || !placeJudged)
    Serial.printf("PLACES here: %s (%.2f, %.2f)\n", where.place >= 0 ? placeText(where.place, where.sub).c_str() : "-", where.placeScore, where.subScore);
  herePlace = where.place; hereSub = where.sub; placeJudged = true;
  renderDirty = true;
  return true;
}

// The brightness log: utc_s,local,from,to,place. Written when the card is free (not while the player
// reads it), to look later for habits by time and place.
void serviceBrightnessLog() {
  if (brightnessLogPending.isEmpty() || !sdReady || media::active() || library::cardSyncRunning()) return;
  File log = SD.open("/supachat-brightness.csv", FILE_APPEND);
  if (log) { log.print(brightnessLogPending); log.close(); }
  brightnessLogPending = "";
}

void logBrightnessChange(uint8_t from, uint8_t to) {
  struct tm wall{};
  char local[8] = "";
  if (getLocalTime(&wall, 10)) snprintf(local, sizeof(local), "%02d:%02d", wall.tm_hour, wall.tm_min);
  String place = herePlace >= 0 ? placeText(herePlace, hereSub) : String("");
  place.replace(",", " ");
  if (brightnessLogPending.length() < 1024)
    brightnessLogPending += String(static_cast<long>(clockNowS())) + "," + local + "," + String(from + 1) + "," + String(to + 1) + "," + place + "\n";
  Serial.printf("BRIGHTNESS %u -> %u at %s %s\n", from + 1, to + 1, local, place.c_str());
}

void saveWifiProfiles() {
  preferences.begin("supachat", false);
  preferences.putUChar("wifi_count", std::min<size_t>(wifiProfiles.size(), 12));
  for (size_t index = 0; index < wifiProfiles.size() && index < 12; index++) {
    preferences.putString(("ssid" + String(index)).c_str(), wifiProfiles[index].ssid);
    preferences.putString(("psk" + String(index)).c_str(), wifiProfiles[index].password);
  }
  preferences.end();
}

void rememberWifi(const String &ssid, const String &password) {
  ListsLock lists;
  auto existing = std::find_if(wifiProfiles.begin(), wifiProfiles.end(),
                               [&](const WifiProfile &profile) { return profile.ssid == ssid; });
  if (existing != wifiProfiles.end()) existing->password = password;
  else {
    if (wifiProfiles.size() >= 12) wifiProfiles.erase(wifiProfiles.begin());
    wifiProfiles.push_back({ssid, password});
  }
  saveWifiProfiles();
}

bool ruleClock(struct tm &value);
bool localBlackout() {
  if (!kBlackoutEnabled) return false;
  struct tm value{};
  if (!ruleClock(value)) return false;
  return value.tm_hour >= 22 || value.tm_hour < 6;
}

// Tones are full-scale and speech isn't, so beside a book or song they sit well below it:
// the system volume, scaled as the master and channel were multiplied before v0.67.
uint8_t toneChannelVolume() {
  const bool listening = media::active() || screenMode == ScreenMode::Library || screenMode == ScreenMode::LibrarySearch || screenMode == ScreenMode::NowPlaying;
  return listening ? static_cast<uint8_t>(systemValue() * kListeningToneVolume / 255) : systemValue();
}

void playNextTone() {
  if (chargingModeActive || voiceRecording || audioPlaying || messageNotificationActive) return;
  const uint32_t now = millis();
  if (now - lastToneAt < kToneIntervalMs || kKeypressSongLength == 0) return;
  lastToneAt = now;
  applyToneVolume(toneChannelVolume());
  M5Cardputer.Speaker.tone(kKeypressSongFrequencies[songPosition], kToneDurationMs, 0, true);
  songPosition = (songPosition + 1) % kKeypressSongLength;
}

// "Can't go there": two falling notes, unlike anything in the key song.
void playDeniedTone() {
  if (chargingModeActive || voiceRecording || audioPlaying || messageNotificationActive) return;
  lastToneAt = millis();
  applyToneVolume(toneChannelVolume());
  M5Cardputer.Speaker.tone(294, 70, 0, true);
  M5Cardputer.Speaker.tone(196, 120, 0, false);
}

// What a changed volume sounds like: one key-song note at the alarm's or media's volume, or a plain key tone.
void playVolumeSample(int row) {
  if (row == 1) { playNextTone(); return; }
  if (chargingModeActive || voiceRecording || audioPlaying || messageNotificationActive) return;
  lastToneAt = millis();
  applyToneVolume(row == 0 ? kVolumeValues[alarmLevel] : mediaValue());
  M5Cardputer.Speaker.tone(880, 120, 0, true);
}

void serviceMessageNotification() {
  if (chargingModeActive) { messageNotificationPending = false; messageNotificationActive = false; return; }
  if (systemLevel == 0) { messageNotificationPending = false; messageNotificationActive = false; return; }
  if (voiceRecording || audioPlaying) return;
  const uint32_t now = millis();
  if (!messageNotificationActive) {
    if (!messageNotificationPending) return;
    messageNotificationPending = false; messageNotificationActive = true;
    messageNotificationPosition = 0; nextMessageNotificationAt = now;
  }
  if (static_cast<int32_t>(now - nextMessageNotificationAt) < 0) return;
  if (messageNotificationPosition >= kMessageNotificationLength) {
    messageNotificationActive = false; return;
  }
  // Channel 0, named: an unnamed channel is any free one, at its own full volume.
  applyToneVolume(systemValue());
  M5Cardputer.Speaker.tone(kMessageNotificationFrequencies[messageNotificationPosition],
                           kMessageNotificationDurations[messageNotificationPosition], 0, true);
  nextMessageNotificationAt = now + kMessageNotificationDurations[messageNotificationPosition] + kMessageNotificationGapMs;
  messageNotificationPosition++;
}

String nextClientId();
void sendEspNowAudio(const int16_t *samples, size_t count);
void flushNearbyFrame(bool last);
void processVoiceBlock(const int16_t *rawSamples) {
  if (chargingModeActive) return;
  // The level control works on a copy: the DMA block is the recorder's.
  int16_t samples[kVoiceCaptureBlock]; memcpy(samples, rawSamples, sizeof(samples));
  micAgc.process(samples, kVoiceCaptureBlock);
  if (retainCurrentVoice && voiceSampleCount + kVoiceCaptureBlock <= kVoiceMaxSamples) {
    if (voiceUsesSd && voiceCaptureFile) {
      xSemaphoreTake(stateMutex, portMAX_DELAY);
      const size_t written = voiceCaptureFile.write(reinterpret_cast<const uint8_t *>(samples), kVoiceCaptureBlock * sizeof(int16_t));
      xSemaphoreGive(stateMutex);
      if (written == kVoiceCaptureBlock * sizeof(int16_t)) voiceSampleCount += kVoiceCaptureBlock;
    } else if (voiceSampleCount + kVoiceCaptureBlock <= voiceSamples.size()) {
      memcpy(voiceSamples.data() + voiceSampleCount, samples, kVoiceCaptureBlock * sizeof(int16_t));
      voiceSampleCount += kVoiceCaptureBlock;
    }
  }
  if (voiceLiveMode && walkieGranted && walkieConnected)
    walkieSocket.sendBIN(reinterpret_cast<const uint8_t *>(samples), kVoiceCaptureBlock * sizeof(int16_t));
  if (voiceLiveMode && kEspNowEnabled && !walkieConnected) sendEspNowAudio(samples, kVoiceCaptureBlock);
  voiceCapturedTotal += kVoiceCaptureBlock;
}

void startVoiceRecording() {
  stopMediaNow();
  if (chargingModeActive || voiceRecording || audioPlaying) return;
  voiceLiveMode = screenMode == ScreenMode::Walkie;
  retainCurrentVoice = !voiceLiveMode && !voiceUploadPending;
  if (retainCurrentVoice) {
    voiceSampleCount = 0; voiceClipReady = false; voiceUsesSd = false;
    if (sdReady) {
      xSemaphoreTake(stateMutex, portMAX_DELAY);
      if (voiceCaptureFile) voiceCaptureFile.close();
      SD.remove(kVoiceClipPath);
      voiceCaptureFile = SD.open(kVoiceClipPath, FILE_WRITE);
      voiceUsesSd = static_cast<bool>(voiceCaptureFile);
      xSemaphoreGive(stateMutex);
    }
  }
  voiceCapturedTotal = 0; voiceDmaRecordIndex = 2; voiceDmaQueued = 0;
  micAgc.reset(); nearbyEncoder = voice::AdpcmState(); nearbyPendingCount = 0; nearbySequence = 0; nearbyTalk = static_cast<uint16_t>(esp_random());
  nearbyLastPacket.clear();
  memset(voiceDmaBlocks, 0, sizeof(voiceDmaBlocks));
  M5Cardputer.Speaker.stop(); M5Cardputer.Speaker.end();
  auto micConfig = M5Cardputer.Mic.config(); micConfig.sample_rate = kVoiceSampleRate;
  // Was 48 (three times M5's default) until v0.57, which clips a voice close to the microphone
  // before anything here can help. The level control (voice::Agc) adds up to 6x for a quiet voice.
  micConfig.magnification = 16; micConfig.noise_filter_level = 8;
  M5Cardputer.Mic.config(micConfig);
  if (!M5Cardputer.Mic.begin()) {
    if (voiceCaptureFile) voiceCaptureFile.close();
    M5Cardputer.Speaker.begin(); applyVolumes();
    walkieStatus = "MIC START FAILED"; retainCurrentVoice = false; renderDirty = true; return;
  }
  voiceRecording = true; voiceStartedAt = millis(); walkieStatus = "RECORDING"; renderDirty = true;
  if (voiceLiveMode && walkieConnected) walkieSocket.sendTXT("{\"type\":\"ptt_start\"}");
}

void stopVoiceRecording() {
  if (!voiceRecording) return;
  const uint32_t drainStarted = millis();
  while (M5Cardputer.Mic.isRecording() && millis() - drainStarted < 250) delay(1);
  // The M5 reference recorder consumes two buffers behind the active DMA
  // target. After DMA stops, retain the final one or two completed blocks.
  const size_t pending = std::min<size_t>(voiceDmaQueued, 2);
  size_t drainIndex = (voiceDmaRecordIndex + (pending == 1 ? 2 : 1)) % 3;
  for (size_t index = 0; index < pending; index++) {
    processVoiceBlock(voiceDmaBlocks[drainIndex]); drainIndex = (drainIndex + 1) % 3;
  }
  if (voiceCaptureFile) {
    xSemaphoreTake(stateMutex, portMAX_DELAY); voiceCaptureFile.flush(); voiceCaptureFile.close(); xSemaphoreGive(stateMutex);
  }
  M5Cardputer.Mic.end(); M5Cardputer.Speaker.begin(); applyVolumes();
  if (voiceLiveMode && kEspNowEnabled && !walkieConnected) flushNearbyFrame(true);
  voiceRecording = false;
  if (retainCurrentVoice) {
    voiceClipReady = voiceSampleCount > 0; voiceUploadPending = voiceClipReady;
    if (voiceUploadPending) voiceClientId = nextClientId();
  }
  walkieGranted = false;
  if (voiceLiveMode && walkieConnected) walkieSocket.sendTXT("{\"type\":\"ptt_stop\"}");
  walkieStatus = voiceLiveMode ? "READY TO TALK" :
      (retainCurrentVoice && voiceClipReady ? "RECORDED - ENTER PLAYS" :
      (voiceUploadPending ? "LAST MESSAGE QUEUED" : "READY"));
  renderDirty = true;
}

bool sendEspNowRaw(const std::vector<uint8_t> &bytes) {
  static const uint8_t broadcast[] = {0xff,0xff,0xff,0xff,0xff,0xff};
  return !bytes.empty() && esp_now_send(broadcast, bytes.data(), bytes.size()) == ESP_OK;
}

// One 30 ms ADPCM frame per packet (voice_codec.h). Each packet goes out again with the next one,
// so a frame is lost only if both copies are; the receiver's replay check drops the copy it already has.
void flushNearbyFrame(bool last) {
  if (!meshReady || !espNowActive) { nearbyPendingCount = 0; return; }
  if (nearbyPendingCount == 0 && !last) return;
  if (nearbyPendingCount < voice::kFrameSamples) memset(nearbyPending + nearbyPendingCount, 0, (voice::kFrameSamples - nearbyPendingCount) * sizeof(int16_t));
  voice::Frame frame{}; frame.sequence = nearbySequence++; frame.talk = nearbyTalk; frame.flags = last ? 1 : 0;
  voice::encodeFrame(nearbyEncoder, nearbyPending, frame);
  nearbyPendingCount = 0;
  EspNowPacket packet{}; packet.magic = kEspNowMagic; packet.type = static_cast<uint8_t>(EspNowType::AudioAdpcm); packet.sequence = ++espNowSequence;
  strncpy(packet.senderId, kDeviceId, sizeof(packet.senderId) - 1); strncpy(packet.senderName, kDeviceName, sizeof(packet.senderName) - 1);
  currentRoomId.copyTo(packet.roomId, sizeof(packet.roomId));
  if (!encryptMeshPacket(packet, reinterpret_cast<const uint8_t *>(&frame), sizeof(frame))) return;
  const uint8_t *bytes = reinterpret_cast<const uint8_t *>(&packet);
  std::vector<uint8_t> current(bytes, bytes + offsetof(EspNowPacket, payload) + packet.payloadLength);
  sendEspNowRaw(current);
  sendEspNowRaw(nearbyLastPacket);
  if (last) sendEspNowRaw(current);  // The last frame has no next packet to ride with.
  nearbyLastPacket.swap(current);
}

void sendEspNowAudio(const int16_t *samples, size_t count) {
  if (!meshReady) return;
  for (size_t offset = 0; offset < count;) {
    const size_t take = std::min(count - offset, voice::kFrameSamples - nearbyPendingCount);
    memcpy(nearbyPending + nearbyPendingCount, samples + offset, take * sizeof(int16_t));
    nearbyPendingCount += take; offset += take;
    if (nearbyPendingCount == voice::kFrameSamples) flushNearbyFrame(false);
  }
}

void captureVoice() {
  if (!voiceRecording) return;
  if (millis() - voiceStartedAt >= kWalkieMaxMs) { stopVoiceRecording(); return; }
  const size_t queuedIndex = voiceDmaRecordIndex;
  if (!M5Cardputer.Mic.record(voiceDmaBlocks[queuedIndex], kVoiceCaptureBlock, kVoiceSampleRate)) return;
  voiceDmaQueued++;
  // Exactly mirror M5's working example: consume the buffer two queue slots
  // behind the one just handed to DMA.
  if (voiceDmaQueued > 2) processVoiceBlock(voiceDmaBlocks[(queuedIndex + 1) % 3]);
  voiceDmaRecordIndex = (queuedIndex + 1) % 3; renderDirty = true;
}

bool queuePlaybackSamples(std::vector<int16_t> samples) {
  if (chargingModeActive || samples.empty() || voiceRecording || mediaLevel == 0 || M5Cardputer.Speaker.isPlaying(0) >= 2) return false;
  // A voice message is media, played on channel 0 between tones.
  M5Cardputer.Mic.end(); M5Cardputer.Speaker.begin(); applyToneVolume(mediaValue());
  auto &buffer = playbackBuffers[playbackBufferIndex]; buffer = std::move(samples);
  const bool queued = M5Cardputer.Speaker.playRaw(buffer.data(), buffer.size(), kVoiceSampleRate, false, 1, 0, false);
  if (queued) playbackBufferIndex = (playbackBufferIndex + 1) % playbackBuffers.size();
  audioPlaying = M5Cardputer.Speaker.isPlaying(0) > 0; return queued;
}

void playSamples(const int16_t *samples, size_t count) {
  if (!samples || !count) return;
  queuePlaybackSamples(std::vector<int16_t>(samples, samples + count));
}

// Live walkie audio, whichever way it came, goes to the speaker 60 ms at a time with two blocks
// queued, so a slow screen redraw doesn't leave the speaker empty.
bool serviceLiveAudio() {
  std::vector<int16_t> block;
  xSemaphoreTake(stateMutex, portMAX_DELAY);
  if (nearbyJitter.active()) {
    block.resize(kPlayBlockSamples);
    size_t filled = 0;
    while (filled < kPlayBlockSamples && nearbyJitter.pull(block.data() + filled, millis())) filled += voice::kFrameSamples;
    block.resize(filled);
  } else if (!socketAudio.empty()) {
    if (!socketAudioPlaying && socketAudio.size() >= kSocketCushionSamples) socketAudioPlaying = true;
    if (socketAudioPlaying) {
      const size_t take = std::min(kPlayBlockSamples, socketAudio.size());
      block.assign(socketAudio.begin(), socketAudio.begin() + take);
      socketAudio.erase(socketAudio.begin(), socketAudio.begin() + take);
    }
  }
  if (socketAudio.empty()) socketAudioPlaying = false;  // Ran dry: wait for a fresh cushion.
  xSemaphoreGive(stateMutex);
  if (block.empty()) return false;
  return queuePlaybackSamples(std::move(block));
}

void serviceAudioPlayback() {
  if (chargingModeActive) return;
  audioPlaying = M5Cardputer.Speaker.isPlaying(0) > 0;
  if (voiceRecording) return;
  while (M5Cardputer.Speaker.isPlaying(0) < 2 && serviceLiveAudio()) {}
  while (M5Cardputer.Speaker.isPlaying(0) < 2 && !incomingAudio.empty()) {
    xSemaphoreTake(stateMutex, portMAX_DELAY); auto samples = std::move(incomingAudio.front()); incomingAudio.pop_front(); xSemaphoreGive(stateMutex);
    if (!queuePlaybackSamples(std::move(samples))) break;
  }
  while (M5Cardputer.Speaker.isPlaying(0) < 2 && localReplayActive && localReplayFile) {
    std::vector<int16_t> samples(kVoicePlaybackBlock);
    xSemaphoreTake(stateMutex, portMAX_DELAY);
    const size_t bytes = localReplayFile.read(reinterpret_cast<uint8_t *>(samples.data()), samples.size() * sizeof(int16_t));
    xSemaphoreGive(stateMutex);
    if (bytes >= 2) { samples.resize(bytes / 2); if (!queuePlaybackSamples(std::move(samples))) break; continue; }
    localReplayFile.close(); localReplayActive = false; walkieStatus = "READY"; renderDirty = true;
  }
  if (voicePlayingMessageId > 0 && !voiceDownloadActive && incomingAudio.empty() && !audioPlaying) {
    voicePlayingMessageId = 0; walkieStatus = "READY"; renderDirty = true;
  }
}

void stopVoicePlayback() {
  voicePlaybackCancelled = true; voiceDownloadRequestedId = 0;
  M5Cardputer.Speaker.stop(0); audioPlaying = false;
  xSemaphoreTake(stateMutex, portMAX_DELAY); incomingAudio.clear(); socketAudio.clear(); socketAudioPlaying = false; nearbyJitter.reset(); xSemaphoreGive(stateMutex);
  for (auto &buffer : playbackBuffers) buffer.clear();
  voicePlayingMessageId = 0; walkieStatus = "STOPPED"; renderDirty = true;
}

std::vector<ChatMessage> voiceInbox() {
  std::vector<ChatMessage> result;
  xSemaphoreTake(stateMutex, portMAX_DELAY);
  for (auto item = messages.rbegin(); item != messages.rend(); ++item) if (item->voice) result.push_back(*item);
  xSemaphoreGive(stateMutex);
  return result;
}

void playSelectedVoiceMessage() {
  if (voicePlayingMessageId > 0 || voiceDownloadRequestedId > 0 || audioPlaying) { stopVoicePlayback(); return; }
  const auto inbox = voiceInbox();
  if (inbox.empty()) { walkieStatus = "NO VOICE MESSAGES"; renderDirty = true; return; }
  voiceInboxSelection = std::min(voiceInboxSelection, static_cast<int>(inbox.size()) - 1);
  voicePlaybackCancelled = false; voiceDownloadRequestedId = inbox[voiceInboxSelection].id;
  walkieStatus = "LOADING"; renderDirty = true;
}

void startLocalReplay() {
  if (!voiceClipReady || voiceRecording || audioPlaying) return;
  if (voiceUsesSd && sdReady) {
    xSemaphoreTake(stateMutex, portMAX_DELAY);
    if (localReplayFile) localReplayFile.close();
    localReplayFile = SD.open(kVoiceClipPath, FILE_READ);
    localReplayActive = static_cast<bool>(localReplayFile);
    xSemaphoreGive(stateMutex);
    if (localReplayActive) { walkieStatus = "REPLAYING"; renderDirty = true; }
  } else playSamples(voiceSamples.data(), voiceSampleCount);
}

void onWalkieEvent(WStype_t type, uint8_t *payload, size_t length) {
  if (chargingModeActive) return;
  if (type == WStype_CONNECTED) { walkieConnected = true; walkieStatus = "READY"; renderDirty = true; return; }
  if (type == WStype_DISCONNECTED) { walkieConnected = false; walkieGranted = false; walkieStatus = "RECONNECTING"; renderDirty = true; return; }
  if (type == WStype_ERROR) {
    walkieConnected = false; walkieGranted = false; walkieStatus = "WS ERROR";
    Serial.printf("walkie error=%.*s heap=%u\n", static_cast<int>(length), payload, ESP.getFreeHeap()); renderDirty = true; return;
  }
  if (type == WStype_TEXT) {
    JsonDocument document; if (deserializeJson(document, payload, length)) return;
    const String event = document["type"] | ""; const String user = document["user"] | "";
    if (event == "ptt_start") { walkieSpeaker = user; walkieGranted = user == kDeviceId; walkieStatus = walkieGranted ? "TRANSMITTING" : (user + " TALKING"); }
    else if (event == "ptt_stop") { walkieSpeaker = ""; walkieGranted = false; walkieStatus = "READY"; }
    else if (event == "busy") walkieStatus = String(document["speaker"] | "OTHER") + " HAS CHANNEL";
    renderDirty = true; return;
  }
  if (type == WStype_BIN && length >= 2 && length % 2 == 0) {
    xSemaphoreTake(stateMutex, portMAX_DELAY);
    for (size_t at = 0; at + 1 < length; at += 2) { int16_t sample; memcpy(&sample, payload + at, 2); socketAudio.push_back(sample); }
    while (socketAudio.size() > kSocketAudioMax) socketAudio.pop_front();
    xSemaphoreGive(stateMutex);
  }
}

// ---- R/C (v0.70; firmware/src/apps/remote/remote_control.h) ----
// The car's packets share ESP-NOW with SupaChat: the radio task only copies them here, by their own magic,
// and the loop hands them to the controller while the app is open.
remote::Controller remoteCar;
bool remoteOpen = false;
uint8_t remoteKeysDown = 0;  // speed keys (bits 1-5) and Space (bit 0) down at the last loop
uint32_t remoteDrawnAt = 0;
struct CarRx { uint8_t mac[6]; uint8_t length; uint8_t data[sizeof(CarMsgHello) + 8]; };
CarRx carRx[4];
uint8_t carRxHead = 0, carRxTail = 0;
portMUX_TYPE carRxMux = portMUX_INITIALIZER_UNLOCKED;

bool queueCarPacket(const uint8_t *mac, const uint8_t *data, int length) {
  uint32_t magic = 0;
  if (length < static_cast<int>(sizeof(CarMsgHeader))) return false;
  memcpy(&magic, data, sizeof(magic));
  if (magic != CAR_PROTO_MAGIC) return false;
  if (!remoteOpen || length > static_cast<int>(sizeof(CarRx::data))) return true;
  portENTER_CRITICAL(&carRxMux);
  const uint8_t next = (carRxHead + 1) % 4;
  if (next != carRxTail) {
    CarRx &slot = carRx[carRxHead]; memcpy(slot.mac, mac, 6); slot.length = static_cast<uint8_t>(length); memcpy(slot.data, data, length);
    carRxHead = next;
  }
  portEXIT_CRITICAL(&carRxMux);
  return true;
}

void onEspNowReceive(const uint8_t *mac, const uint8_t *data, int length) {
  if (chargingModeActive) return;
  if (queueCarPacket(mac, data, length)) return;  // the R/C app's car, not SupaChat
  if (length < static_cast<int>(offsetof(EspNowPacket, payload))) return;
  const auto *packet = reinterpret_cast<const EspNowPacket *>(data);
  if (packet->magic != kEspNowMagic || packet->payloadLength > sizeof(packet->payload) ||
      static_cast<int>(offsetof(EspNowPacket, payload) + packet->payloadLength) > length ||
      String(packet->senderId) == kDeviceId || String(packet->roomId) != currentRoomId) return;
  FoxPeer *peer = rememberFoxPeer(mac, packet->senderId, packet->senderName);
  lastNearbyAt = millis();
  if (packet->type == static_cast<uint8_t>(EspNowType::Beacon)) { renderDirty = true; return; }
  std::vector<uint8_t> plain; if (!decryptMeshPacket(*packet, plain) || !acceptMeshNonce(packet->nonce)) return;
  const EspNowType type = static_cast<EspNowType>(packet->type);
  if (type >= EspNowType::FoxBeacon && type <= EspNowType::PackObservation) {
    if (type == EspNowType::PlacePrintResult && plain.size() == sizeof(supachat::fox::PlacePrint) &&
        foxState != FoxState::Idle && String(packet->senderId) == foxTargetId) {
      supachat::fox::PlacePrint remote{}; memcpy(&remote, plain.data(), sizeof(remote));
      remote.count = std::min<uint8_t>(remote.count, supachat::fox::kMaxPlacePrintEntries);
      foxPlaceMatch = supachat::fox::match(foxLocalPrint, remote); foxState = FoxState::Guiding;
      foxLastPacketAt = millis(); renderDirty = true; return;
    }
    if (type == EspNowType::PackObservation) {
      if (plain.size() != sizeof(supachat::fox::PackObservation)) return;
      supachat::fox::PackObservation observation{}; memcpy(&observation, plain.data(), sizeof(observation));
      if (observation.sessionId == foxSessionId && String(observation.quarryId) == foxTargetId && foxState != FoxState::TargetActive) {
        recordPackEvidence(packet->senderId, observation); renderDirty = true;
      }
      return;
    }
    if (plain.size() != sizeof(FoxControl)) return;
    FoxControl control{}; memcpy(&control, plain.data(), sizeof(control));
    if (control.sessionId == 0) return;
    if (type == EspNowType::FoxBeacon && control.role == 0 && String(control.targetId) != kDeviceId &&
        (foxState == FoxState::Idle || foxState == FoxState::Selecting)) {
      FoxPeer *quarry = findFoxPeerById(control.targetId);
      if (quarry) {
        foxPackInviteSession = control.sessionId; foxPackInviteAt = millis();
        memset(foxPackInviteQuarryId, 0, sizeof(foxPackInviteQuarryId)); memset(foxPackInviteQuarryName, 0, sizeof(foxPackInviteQuarryName)); memset(foxPackInviteHunterName, 0, sizeof(foxPackInviteHunterName));
        strncpy(foxPackInviteQuarryId, quarry->id, sizeof(foxPackInviteQuarryId) - 1); strncpy(foxPackInviteQuarryName, quarry->name, sizeof(foxPackInviteQuarryName) - 1);
        strncpy(foxPackInviteHunterName, packet->senderName, sizeof(foxPackInviteHunterName) - 1); renderDirty = true;
      }
      return;
    }
    if (type == EspNowType::FindStart && String(control.targetId) == kDeviceId) {
      if (voiceRecording || audioPlaying) return;
      strncpy(foxTargetId, packet->senderId, sizeof(foxTargetId) - 1);
      strncpy(foxTargetName, packet->senderName, sizeof(foxTargetName) - 1);
      memcpy(foxTargetMac, mac, 6); foxSessionId = control.sessionId; foxStartedAt = millis();
      foxLastPacketAt = millis(); foxState = FoxState::TargetActive;
      screenMode = ScreenMode::FoxFinding;
      foxEnterLocalOnlyRequested = !localOnlyMode; foxAckRequested = true; renderDirty = true; return;
    }
    if (type == EspNowType::PlacePrintRequest && foxState == FoxState::TargetActive && control.sessionId == foxSessionId && String(control.targetId) == kDeviceId) {
      foxScanRequested = true; foxSendPlaceResult = true; foxLastPacketAt = millis(); return;
    }
    if (control.sessionId != foxSessionId || String(packet->senderId) != foxTargetId) return;
    foxLastPacketAt = millis();
    if (peer && peer->rssiAt && millis() - peer->rssiAt < 2000 && peer->rssiAt != foxLastConsumedRssiAt) { foxLastConsumedRssiAt = peer->rssiAt; foxRssiTrend.add(peer->rssi); }
    if (type == EspNowType::FoxBeacon && foxState == FoxState::SignalLost) foxState = FoxState::Guiding;
    if (type == EspNowType::FindAck && foxState == FoxState::Requesting) {
      foxState = FoxState::Acquiring; foxScanRequested = true; foxRequestPlaceAfterScan = true;
    } else if (type == EspNowType::PlacePrintRequest && foxState == FoxState::TargetActive) {
      foxScanRequested = true; foxSendPlaceResult = true;
    } else if (type == EspNowType::FindEnd) stopFoxFinding(false);
    renderDirty = true; return;
  }
  if (packet->type == static_cast<uint8_t>(EspNowType::Audio) && plain.size() % 2 == 0) {
    // Raw PCM from firmware before v0.57: it gets the same cushion as walkie-socket audio.
    if (stateMutex) {
      xSemaphoreTake(stateMutex, portMAX_DELAY);
      for (size_t at = 0; at + 1 < plain.size(); at += 2) { int16_t sample; memcpy(&sample, plain.data() + at, 2); socketAudio.push_back(sample); }
      while (socketAudio.size() > kSocketAudioMax) socketAudio.pop_front();
      xSemaphoreGive(stateMutex);
    }
  } else if (packet->type == static_cast<uint8_t>(EspNowType::AudioAdpcm) && plain.size() == sizeof(voice::Frame)) {
    voice::Frame frame; memcpy(&frame, plain.data(), sizeof(frame));
    if (stateMutex) { xSemaphoreTake(stateMutex, portMAX_DELAY); nearbyJitter.push(frame, millis()); xSemaphoreGive(stateMutex); }
  } else if (packet->type == static_cast<uint8_t>(EspNowType::TextAck)) {
    char clientId[sizeof(packet->clientId) + 1]{}; memcpy(clientId, packet->clientId, sizeof(packet->clientId));
    if (stateMutex) {
      xSemaphoreTake(stateMutex, portMAX_DELAY);
      for (auto &send : nearbySends) if (send.clientId == clientId && send.heardBy < 255) send.heardBy++;
      for (auto &message : messages)
        if (message.clientId == clientId && message.authorId == kDeviceId && message.queued) { message.state = message.state == "failed" ? message.state : String("heard"); renderDirty = true; }
      xSemaphoreGive(stateMutex);
    }
  } else if (packet->type == static_cast<uint8_t>(EspNowType::Text) && packet->payloadLength > 0) {
    char clientId[sizeof(packet->clientId) + 1]{}; memcpy(clientId, packet->clientId, sizeof(packet->clientId));
    char text[sizeof(packet->payload) + 1]{}; memcpy(text, plain.data(), std::min(plain.size(), sizeof(packet->payload)));
    ChatMessage message; message.roomId = currentRoomId; message.clientId = clientId; message.authorId = packet->senderId; message.authorName = packet->senderName;
    message.body = text; message.state = "nearby";
    if (stateMutex) {
      bool inserted = false;
      xSemaphoreTake(stateMutex, portMAX_DELAY);
      if (std::none_of(messages.begin(), messages.end(), [&](const ChatMessage &item){ return item.clientId == message.clientId; })) {
        messages.push_back(message); trimHistory(); saveHistoryLocked(); inserted = true;
      }
      xSemaphoreGive(stateMutex);
      if (inserted) messageNotificationPending = true;
      // Acknowledge every copy, so a sender whose first answer was lost still hears one. Sent from
      // the main loop: this runs on the Wi-Fi task.
      xSemaphoreTake(stateMutex, portMAX_DELAY); if (pendingNearbyAcks.size() < 8) pendingNearbyAcks.push_back(String(clientId)); xSemaphoreGive(stateMutex);
      renderDirty = true;
    }
  }
}

void initializeEspNow() {
  if (chargingModeActive || espNowActive) return;
  if (esp_now_init() != ESP_OK) return;
  esp_now_register_recv_cb(onEspNowReceive);
  esp_wifi_set_promiscuous_rx_cb(onFoxPromiscuousPacket);
  esp_wifi_set_promiscuous(true);
  esp_now_peer_info_t peer{}; memset(peer.peer_addr, 0xff, 6); peer.channel = 0; peer.ifidx = WIFI_IF_STA; peer.encrypt = false;
  if (!esp_now_is_peer_exist(peer.peer_addr)) esp_now_add_peer(&peer);
  espNowActive = true;
}

void collectFoxPlacePrint() {
  uint8_t primary = kEspNowFallbackChannel; wifi_second_chan_t secondary = WIFI_SECOND_CHAN_NONE;
  esp_wifi_get_channel(&primary, &secondary);
  const uint32_t started = millis();
  const int count = WiFi.scanNetworks(false, true, false, 120);
  std::vector<supachat::fox::PlacePrintEntry> entries;
  entries.reserve(std::max(0, count));
  for (int index = 0; index < count; ++index) {
    const uint8_t *bssid = WiFi.BSSID(index); if (!bssid) continue;
    supachat::fox::PlacePrintEntry entry{}; memcpy(entry.bssid, bssid, 6);
    entry.rssi = static_cast<int8_t>(std::max(-127, std::min(0, static_cast<int>(WiFi.RSSI(index)))));
    entry.channel = static_cast<uint8_t>(WiFi.channel(index)); entries.push_back(entry);
  }
  WiFi.scanDelete();
  std::sort(entries.begin(), entries.end(), [](const supachat::fox::PlacePrintEntry &left, const supachat::fox::PlacePrintEntry &right) { return left.rssi > right.rssi; });
  foxLocalPrint = {}; foxLocalPrint.scanMs = static_cast<uint16_t>(std::min<uint32_t>(65535, millis() - started));
  foxLocalPrint.truncated = entries.size() > supachat::fox::kMaxPlacePrintEntries;
  foxLocalPrint.count = static_cast<uint8_t>(std::min(entries.size(), supachat::fox::kMaxPlacePrintEntries));
  for (uint8_t index = 0; index < foxLocalPrint.count; ++index) foxLocalPrint.entries[index] = entries[index];
  if (WiFi.status() != WL_CONNECTED) esp_wifi_set_channel(primary, secondary);
  foxLastPlaceScanAt = millis();
  if (foxRequestPlaceAfterScan) { foxRequestPlaceAfterScan = false; sendFoxControl(EspNowType::PlacePrintRequest); }
  if (foxSendPlaceResult) { sendFoxPacket(EspNowType::PlacePrintResult, &foxLocalPrint, sizeof(foxLocalPrint)); foxSendPlaceResult = false; }
  renderDirty = true;
}

void serviceFoxFinding() {
  if (foxEnterLocalOnlyRequested) { foxEnterLocalOnlyRequested = false; foxForcedLocalOnly = true; setLocalOnlyMode(true); }
  if (foxRestoreWifiRequested) { foxRestoreWifiRequested = false; setLocalOnlyMode(false); }
  if (foxAckRequested) { foxAckRequested = false; sendFoxControl(EspNowType::FindAck); }
  if (foxState == FoxState::Idle || foxState == FoxState::Selecting) {
    for (size_t index = 0; index < foxPeerCount;) {
      if (millis() - foxPeers[index].seenAt <= supachat::fox::kPeerFreshMs) { ++index; continue; }
      foxPeers[index] = foxPeers[foxPeerCount - 1]; --foxPeerCount;
    }
    foxPeerSelection = std::max(0, std::min(foxPeerSelection, std::max(0, static_cast<int>(foxPeerCount) - 1)));
    if (foxPackInviteAt && millis() - foxPackInviteAt > supachat::fox::kPeerFreshMs) { foxPackInviteSession = 0; foxPackInviteAt = 0; }
    return;
  }
  const uint32_t now = millis();
  if (now - foxStartedAt >= supachat::fox::kSessionExpiryMs) { stopFoxFinding(); screenMode = ScreenMode::FoxFinding; renderDirty = true; return; }
  if (now - foxLastBeaconAt >= supachat::fox::kFoxBeaconMs) { sendFoxControl(EspNowType::FoxBeacon); foxLastBeaconAt = now; }
  if (foxState != FoxState::TargetActive && now - foxLastPackObservationAt >= supachat::fox::kPackObservationMs) { sendPackObservation(); foxLastPackObservationAt = now; }
  FoxPeer *peer = findFoxPeerByMac(foxTargetMac);
  if (peer && peer->rssiAt != foxLastConsumedRssiAt && now - peer->rssiAt < 1500) { foxLastConsumedRssiAt = peer->rssiAt; foxRssiTrend.add(peer->rssi); renderDirty = true; }
  if (foxLastPacketAt && now - foxLastPacketAt > supachat::fox::kSignalLostMs && foxState != FoxState::TargetActive) foxState = FoxState::SignalLost;
  if (foxState == FoxState::Guiding && now - foxLastPlaceScanAt >= kFoxPlaceRescanMs) {
    foxState = FoxState::Acquiring; foxScanRequested = true; foxRequestPlaceAfterScan = true;
  }
}

void sendEspNowBeacon() {
  if (chargingModeActive || !espNowActive) return;
  static const uint8_t broadcast[] = {0xff,0xff,0xff,0xff,0xff,0xff};
  EspNowPacket packet{}; packet.magic = kEspNowMagic; packet.type = static_cast<uint8_t>(EspNowType::Beacon); packet.sequence = ++espNowSequence;
  strncpy(packet.senderId, kDeviceId, sizeof(packet.senderId) - 1); strncpy(packet.senderName, kDeviceName, sizeof(packet.senderName) - 1);
  currentRoomId.copyTo(packet.roomId, sizeof(packet.roomId));
  esp_now_send(broadcast, reinterpret_cast<uint8_t *>(&packet), offsetof(EspNowPacket, payload)); lastEspNowBeaconAt = millis();
}

bool connectKnownWifi() {
  if (chargingModeActive) return false;
  if (WiFi.status() == WL_CONNECTED) return true;
  WiFi.mode(WIFI_STA);
  radioAwake = false; WiFi.setSleep(true);  // applyRadioSleep() decides once joined.
  networkStatus = "SCANNING"; renderDirty = true;
  const int count = WiFi.scanNetworks(false, true);
  int bestProfile = -1; int bestRssi = -1000;
  String joinSsid, joinPassword;
  {
    ListsLock lists;
    for (int scan = 0; scan < count; scan++) {
      for (int profile = 0; profile < static_cast<int>(wifiProfiles.size()); profile++) {
        if (WiFi.SSID(scan) == wifiProfiles[profile].ssid && WiFi.RSSI(scan) > bestRssi) { bestProfile = profile; bestRssi = WiFi.RSSI(scan); }
      }
    }
    if (bestProfile >= 0) { joinSsid = wifiProfiles[bestProfile].ssid; joinPassword = wifiProfiles[bestProfile].password; }
  }
  WiFi.scanDelete();
  if (chargingModeActive) return false;
  if (bestProfile < 0) {
    if (kEspNowEnabled) esp_wifi_set_channel(kEspNowFallbackChannel, WIFI_SECOND_CHAN_NONE);
    networkStatus = "ESPNOW ONLY"; return false;
  }
  networkStatus = "JOINING"; renderDirty = true;
  if (chargingModeActive) return false;
  WiFi.begin(joinSsid.c_str(), joinPassword.c_str());
  const uint32_t started = millis();
  while (!chargingModeActive && WiFi.status() != WL_CONNECTED && millis() - started < 12000) vTaskDelay(pdMS_TO_TICKS(100));
  if (chargingModeActive) { WiFi.disconnect(false, false); return false; }
  if (WiFi.status() != WL_CONNECTED) { Serial.printf("WIFI join %s failed status=%d\n", joinSsid.c_str(), WiFi.status()); WiFi.disconnect(false, false); networkStatus = "JOIN FAILED"; return false; }
  currentSsid = WiFi.SSID(); networkStatus = "ONLINE"; renderDirty = true;
  Serial.printf("WIFI joined %s channel %d rssi %d free %u largest %u\n", joinSsid.c_str(), WiFi.channel(), WiFi.RSSI(), ESP.getFreeHeap(), ESP.getMaxAllocHeap());
  return true;
}

// ---- How far the clock can be trusted (docs/morning-overview.md, part A) ----
// The chip keeps counting through light sleep and a restart, but not a power-on. What it knew is kept in NVS
// (namespace "clock") so a restart, sleep or a pulled battery never leaves a blank clock.
clocktrust::State clockTrust;
uint32_t lastClockMarkAt = 0;
// SNTP's callback runs on lwIP's task: it leaves the answer here and the loop takes it in.
volatile bool clockSyncArrived = false;
volatile int64_t clockSyncAtUs = 0;
volatile uint32_t clockSyncAtMs = 0;
bool wifiWasJoined = false;  // The network task's: a new join asks the time servers again.
// What the clock read just before, in the loop, to measure the drift a sync corrects.
int64_t clockShadowUs = 0;
uint32_t clockShadowMs = 0;
// The chip's clock just before a time server's answer set it (sntp_sync_time below): the drift, measured.
volatile int64_t clockBeforeSyncUs = 0;
volatile bool clockBeforeSyncKnown = false;
// What the last sync found, for STATUS and the log: drift (server minus chip), hours since the sync before,
// and of those, hours spent in light sleep, which runs on the chip's internal oscillator.
float lastDriftS = 0, lastDriftOverH = -1, lastDriftAsleepH = 0;
bool lastDriftKnown = false;
uint64_t asleepUsSinceSync = 0;   // light sleep since the last sync, by the chip's own count
bool alarmCheckAsking = false;    // set while the pre-alarm check waits for a time server (serviceSleep)
uint32_t clockSyncCount = 0;      // answers taken in, so a waiting check can tell one came
const char *clockCheckWhy = "sync";  // what asked for the next answer, for the log: alarm-check, night-check
volatile bool clockAskWanted = false;  // the network task asks the time servers again once joined

int64_t clockNowUs() { timeval now{}; gettimeofday(&now, nullptr); return static_cast<int64_t>(now.tv_sec) * 1000000 + now.tv_usec; }
int64_t clockNowS() { return clockNowUs() / 1000000; }
clocktrust::Tier clockTier() { return clocktrust::tier(clockTrust, clockNowS()); }

void saveClockState(bool includeBoot = false) {
  Preferences clockStore;
  if (!clockStore.begin("clock", false)) return;
  // UTC seconds fit 32 bits until 2106.
  clockStore.putUInt("synced", static_cast<uint32_t>(clockTrust.synced));
  clockStore.putUInt("hwm", static_cast<uint32_t>(clockTrust.mark));
  if (includeBoot) clockStore.putUInt("boot", static_cast<uint32_t>(clockNowS()));
  clockStore.end();
}

void onTimeSynced(struct timeval *value) {
  clockSyncAtUs = value ? static_cast<int64_t>(value->tv_sec) * 1000000 + value->tv_usec : clockNowUs();
  clockSyncAtMs = millis(); clockSyncArrived = true; clockFromNtp = true;
}

// Replaces ESP-IDF's weak sntp_sync_time (esp_sntp.h says to, to change how an answer is applied): the same
// immediate set, with the chip's own reading taken just before, so each sync measures the drift exactly,
// whatever millis() did in light sleep (it runs on the same oscillator there).
extern "C" void sntp_sync_time(struct timeval *value) {
  clockBeforeSyncUs = clockNowUs(); clockBeforeSyncKnown = true;
  settimeofday(value, nullptr);
  sntp_set_sync_status(SNTP_SYNC_STATUS_COMPLETED);
  onTimeSynced(value);
}

// The clock is seeded from the build time, so a plausible year proves nothing: only SNTP's callback
// says a server answered. SNTP keeps polling after this, so a first try that fails is not the last.
void ensureTime() {
  if (ntpAttempted) return;
  ntpAttempted = true;
  sntp_set_time_sync_notification_cb(onTimeSynced);
  configTzTime("EST5EDT,M3.2.0/2,M11.1.0/2", "time.cloudflare.com", "time.google.com", "pool.ntp.org");
  const uint32_t started = millis();
  while (millis() - started < kTimeWaitMs) {
    if (clockFromNtp) { timeKnown = true; timeSyncedByNtp = true; return; }
    vTaskDelay(pdMS_TO_TICKS(200));
  }
}

// The firmware's build time (UTC as written by the compiler's clock, close enough): the floor for TLS checks.
int64_t buildEpoch() {
  static const char *months = "JanFebMarAprMayJunJulAugSepOctNovDec";
  char monthName[4]{};
  int day = 0, year = 0, hour = 0, minute = 0, second = 0;
  if (sscanf(__DATE__, "%3s %d %d", monthName, &day, &year) != 3 ||
      sscanf(__TIME__, "%d:%d:%d", &hour, &minute, &second) != 3) return 0;
  const char *month = strstr(months, monthName);
  if (!month) return 0;
  struct tm build{};
  build.tm_year = year - 1900; build.tm_mon = static_cast<int>((month - months) / 3);
  build.tm_mday = day; build.tm_hour = hour; build.tm_min = minute; build.tm_sec = second;
  setenv("TZ", "UTC0", 1); tzset();
  const time_t epoch = mktime(&build);
  setenv("TZ", "EST5EDT,M3.2.0/2,M11.1.0/2", 1); tzset();
  return epoch > 1704067200 ? static_cast<int64_t>(epoch) : 0;
}

// At boot, before anything sets the clock: keep the chip's time if it survived, otherwise start from the last
// time known. Either way there is a time to show; clockTier() says how far to trust it.
void startClock() {
  clocktrust::Stored stored;
  Preferences clockStore;
  if (clockStore.begin("clock", true)) {
    stored.synced = clockStore.getUInt("synced", 0); stored.boot = clockStore.getUInt("boot", 0); stored.mark = clockStore.getUInt("hwm", 0);
    clockStore.end();
  }
  const esp_reset_reason_t reason = esp_reset_reason();
  const bool powerOn = reason == ESP_RST_POWERON || reason == ESP_RST_BROWNOUT || reason == ESP_RST_UNKNOWN;
  const int64_t chipNow = clockNowS();
  const clocktrust::Boot boot = clocktrust::onBoot(stored, chipNow, powerOn, buildEpoch());
  clockTrust = boot.state;
  if (boot.setTo > 0) { timeval value{static_cast<time_t>(boot.setTo), 0}; settimeofday(&value, nullptr); }
  setenv("TZ", "EST5EDT,M3.2.0/2,M11.1.0/2", 1); tzset();
  timeKnown = true;
  clockShadowUs = clockNowUs(); clockShadowMs = millis();
  saveClockState(true);
  static const char *const kTierNames[] = {"synced", "estimated", "unknown"};
  Serial.printf("CLOCK boot reset=%d chip=%lld kept=%d set=%lld synced=%lld mark=%lld last_boot=%lld tier=%s\n", static_cast<int>(reason),
                static_cast<long long>(chipNow), clockTrust.chipKept, static_cast<long long>(boot.setTo), static_cast<long long>(stored.synced),
                static_cast<long long>(stored.mark), static_cast<long long>(stored.boot), kTierNames[static_cast<int>(clockTier())]);
}

// In the loop: takes in a time server's answer (logging the drift it corrected), keeps the high-water mark.
void serviceClockTrust() {
  const uint32_t nowMs = millis();
  if (clockSyncArrived) {
    clockSyncArrived = false;
    const int64_t syncUs = clockSyncAtUs;
    const clocktrust::Tier was = clocktrust::tier(clockTrust, clockShadowUs / 1000000);
    // The chip's reading just before the answer set it; without one (never on a device), the last loop
    // reading plus the time since by millis().
    const int64_t expectedUs = clockBeforeSyncKnown ? static_cast<int64_t>(clockBeforeSyncUs)
                                                    : clockShadowUs + static_cast<int64_t>(static_cast<int32_t>(clockSyncAtMs - clockShadowMs)) * 1000;
    clockBeforeSyncKnown = false;
    const double driftS = static_cast<double>(syncUs - expectedUs) / 1e6;
    const double sinceH = clockTrust.synced > 0 ? static_cast<double>(syncUs / 1000000 - clockTrust.synced) / 3600.0 : -1;
    const double asleepH = static_cast<double>(asleepUsSinceSync) / 3.6e9;
    lastDriftS = driftS; lastDriftOverH = sinceH; lastDriftAsleepH = asleepH; lastDriftKnown = true; asleepUsSinceSync = 0;
    clockSyncCount++;
    static const char *const kTierNames[] = {"synced", "estimated", "unknown"};
    const char *why = clockCheckWhy; clockCheckWhy = "sync";
    Serial.printf("CLOCK sync drift %+.1f s after %.1f h (%.1f h asleep), was %s, %s\n", driftS, sinceH, asleepH, kTierNames[static_cast<int>(was)], why);
    if (sdReady && !media::active() && !library::cardSyncRunning()) {
      // utc_s,firmware,tier_before,hours_since_sync,drift_s,hours_asleep,why: how far the chip's clock wanders,
      // per device. Drift is the server's time minus the chip's: negative means the chip ran fast.
      File log = SD.open("/supachat-clock.csv", FILE_APPEND);
      if (log) { log.printf("%lld,%s,%s,%.1f,%.2f,%.2f,%s\n", static_cast<long long>(syncUs / 1000000), kFirmwareVersion, kTierNames[static_cast<int>(was)], sinceH, driftS, asleepH, why); log.close(); }
    }
    clocktrust::onSync(clockTrust, syncUs / 1000000);
    saveClockState(); lastClockMarkAt = nowMs; renderDirty = true;
  }
  if (nowMs - clockShadowMs >= 1000) { clockShadowUs = clockNowUs(); clockShadowMs = nowMs; }
  if (nowMs - lastClockMarkAt >= 10 * 60000u) {
    lastClockMarkAt = nowMs;
    if (clocktrust::advanceMark(clockTrust, clockNowS())) saveClockState();
  }
}

// Before light sleep: the latest trusted time, in case the battery runs out while asleep.
void markClockNow() { if (clocktrust::advanceMark(clockTrust, clockNowS())) saveClockState(); lastClockMarkAt = millis(); }

String easternClockText() {
  if (!timeKnown) return "--:--";
  struct tm value{};
  if (!getLocalTime(&value, 20)) return "--:--";
  const int hour = value.tm_hour % 12 == 0 ? 12 : value.tm_hour % 12;
  char clockText[10]{};
  // ~ on a clock the chip kept since its last sync, ? on one guessed after a power loss.
  const clocktrust::Tier tier = clockTier();
  const char *mark = tier == clocktrust::Tier::Synced ? "" : tier == clocktrust::Tier::Estimated ? "~" : "?";
  snprintf(clockText, sizeof(clockText), "%s%d:%02d%c", mark, hour, value.tm_min, value.tm_hour < 12 ? 'A' : 'P');
  return String(clockText);
}

void serviceClockRender() {
  const uint32_t now = millis();
  if (now - lastClockCheckAt < 1000) return;
  lastClockCheckAt = now;
  struct tm value{};
  if (timeKnown && getLocalTime(&value, 20) && value.tm_min != lastClockMinute) {
    lastClockMinute = value.tm_min;
    renderDirty = true;
  }
}

void sampleBattery(bool force = false) {
  const uint32_t now = millis();
  if (!force && now - lastBatterySampleAt < kBatterySampleMs) return;
  lastBatterySampleAt = now;
  const int nextVoltage = M5Cardputer.Power.getBatteryVoltage();
  if (batteryFilteredMv <= 0.0f) batteryFilteredMv = nextVoltage;
  else batteryFilteredMv += (nextVoltage - batteryFilteredMv) * 0.12f;

  // Cardputer ADV exposes no direct VBUS signal. Only claim charging when an
  // idle device shows a sustained upward voltage trend. User activity changes
  // load, so discard the trend window instead of classifying those samples.
  if (now - lastUserInputAt < kPowerIdleAfterInputMs) {
    powerTrendCount = 0;
  } else {
    if (powerTrendCount < kPowerTrendSamples) powerTrendVoltages[powerTrendCount++] = nextVoltage;
    else {
      std::move(powerTrendVoltages.begin() + 1, powerTrendVoltages.end(), powerTrendVoltages.begin());
      powerTrendVoltages.back() = nextVoltage;
    }
    if (powerTrendCount == kPowerTrendSamples) {
      bool steadilyRising = powerTrendVoltages.back() - powerTrendVoltages.front() >= kPowerTrendMinimumRiseMv;
      for (size_t index = 1; index < powerTrendVoltages.size() && steadilyRising; index++)
        steadilyRising = powerTrendVoltages[index] + kPowerTrendNoiseToleranceMv >= powerTrendVoltages[index - 1];
      if (steadilyRising != externalPowerDetected) {
        externalPowerDetected = steadilyRising;
        if (steadilyRising) lastBatteryAdjustAt = now - kBatteryFastRiseStepMs;
        renderDirty = true;
      }
    }
  }

  // Approximate a single-cell LiPo's nonlinear resting-voltage curve. The
  // stateful/rate-limited estimate is more important than any one ADC sample:
  // USB and load changes can move the measured voltage by tens of millivolts.
  static constexpr int voltagePoints[] = {3300, 3500, 3600, 3700, 3750, 3800, 3850, 3900, 4000, 4100, 4200};
  static constexpr int percentPoints[] = {0, 5, 12, 25, 38, 52, 65, 76, 86, 94, 100};
  const int filteredMv = static_cast<int>(batteryFilteredMv + 0.5f);
  int targetLevel = 100;
  if (filteredMv <= voltagePoints[0]) targetLevel = 0;
  else {
    for (size_t index = 1; index < sizeof(voltagePoints) / sizeof(voltagePoints[0]); ++index) {
      if (filteredMv <= voltagePoints[index]) {
        const int spanMv = voltagePoints[index] - voltagePoints[index - 1];
        targetLevel = percentPoints[index - 1] +
          (filteredMv - voltagePoints[index - 1]) * (percentPoints[index] - percentPoints[index - 1]) / spanMv;
        break;
      }
    }
  }

  const int previousLevel = batteryLevel;
  if (batteryLevel < 0) {
    batteryLevel = persistedBatteryLevel >= 0 ? persistedBatteryLevel : targetLevel;
    lastBatteryAdjustAt = now;
  } else if (targetLevel != batteryLevel) {
    const uint32_t stepMs = targetLevel > batteryLevel
      ? (externalPowerDetected ? kBatteryFastRiseStepMs : kBatteryRiseStepMs)
      : kBatteryFallStepMs;
    if (now - lastBatteryAdjustAt >= stepMs) {
      batteryLevel += targetLevel > batteryLevel ? 1 : -1;
      lastBatteryAdjustAt = now;
    }
  }
  if ((persistedBatteryLevel < 0 || now - lastBatteryPersistAt >= kBatteryPersistMs) &&
      batteryLevel != persistedBatteryLevel) {
    preferences.begin("supachat", false);
    preferences.putInt("battery_soc", batteryLevel);
    preferences.end();
    persistedBatteryLevel = batteryLevel;
    lastBatteryPersistAt = now;
  }
  if (batteryLevel != previousLevel) renderDirty = true;
  // A raw reading can move every second. Keep sampling it for the battery
  // model, but do not repaint the entire charging screen for ADC noise.
  if (!chargingModeActive && nextVoltage != batteryVoltageMv) renderDirty = true;
  batteryVoltageMv = nextVoltage;
}

const char *chargeTrendName(ChargeTrend trend) {
  switch (trend) {
    case ChargeTrend::Rising: return "RISING";
    case ChargeTrend::Flat: return "FLAT";
    case ChargeTrend::Falling: return "FALLING";
    case ChargeTrend::Unstable: return "UNSTABLE";
    default: return "WAITING";
  }
}

void appendChargeLog(const char *event, const char *detail = "") {
  if (!sdReady) return;
  // One older log is kept beside the current one, so the pair can't outgrow the card.
  File existing = SD.open(kChargeLogPath, FILE_READ);
  if (existing) {
    const size_t size = existing.size();
    existing.close();
    if (size > kChargeLogMaxBytes) { SD.remove(kChargeLogOldPath); SD.rename(kChargeLogPath, kChargeLogOldPath); }
  }
  const bool writeHeader = !SD.exists(kChargeLogPath);
  File file = SD.open(kChargeLogPath, FILE_APPEND);
  if (!file) return;
  if (writeHeader) file.println("schema_version,device_id,firmware_version,session_id,elapsed_s,event,raw_mv,filtered_mv,estimated_pct,trend,detail");
  const uint32_t elapsed = chargingModeActive ? (millis() - chargeSessionStartedAt) / 1000 : 0;
  file.printf("1,%s,%s,%08lx,%lu,%s,%d,%d,%d,%s,%s\n", kDeviceId, kFirmwareVersion,
              static_cast<unsigned long>(chargeSessionId), static_cast<unsigned long>(elapsed), event,
              batteryVoltageMv, static_cast<int>(batteryFilteredMv + 0.5f), batteryLevel,
              chargeTrendName(chargeTrend), detail);
  file.close();
}

ChargeTrend classifyChargeTrend(int nextMv) {
  constexpr size_t kWindow = 6;
  int values[kWindow]{};
  size_t count = 0;
  const size_t previous = std::min(chargePlotCount, kWindow - 1);
  const size_t start = chargePlotCount - previous;
  for (size_t index = start; index < chargePlotCount; index++) values[count++] = chargePlot[index].filteredMv;
  values[count++] = nextMv;
  if (count < 3) return ChargeTrend::Waiting;
  int minimum = values[0], maximum = values[0];
  for (size_t index = 1; index < count; index++) { minimum = std::min(minimum, values[index]); maximum = std::max(maximum, values[index]); }
  const int delta = values[count - 1] - values[0];
  if (delta >= kChargeTrendThresholdMv) return ChargeTrend::Rising;
  if (delta <= -kChargeTrendThresholdMv) return ChargeTrend::Falling;
  if (maximum - minimum <= kChargeTrendThresholdMv) return ChargeTrend::Flat;
  return ChargeTrend::Unstable;
}

void addChargePlotPoint(bool logSample = true) {
  if (!chargingModeActive || batteryFilteredMv <= 0) return;
  const int filteredMv = static_cast<int>(batteryFilteredMv + 0.5f);
  const ChargeTrend previousTrend = chargeTrend;
  chargeTrend = classifyChargeTrend(filteredMv);
  if (chargePlotCount == chargePlot.size()) {
    std::move(chargePlot.begin() + 1, chargePlot.end(), chargePlot.begin());
    chargePlotCount--;
  }
  ChargePlotPoint point;
  point.elapsedSeconds = (millis() - chargeSessionStartedAt) / 1000;
  point.filteredMv = static_cast<uint16_t>(std::max(0, filteredMv));
  point.estimatedPercent = static_cast<uint8_t>(std::max(0, batteryLevel));
  point.trend = chargeTrend;
  chargePlot[chargePlotCount++] = point;
  if (logSample) appendChargeLog("SAMPLE");
  if (chargeTrend != previousTrend && chargeTrend != ChargeTrend::Waiting)
    appendChargeLog((String("TREND_") + chargeTrendName(chargeTrend)).c_str());
  renderDirty = true;
}

void enterChargingMode() {
  stopMediaNow();
  library::stopCardSync(3000);
  if (chargingModeActive) return;
  chargingModeActive = true;
  inputQuarantined = true;
  chargingDimmed = false;
  lastUserInputAt = millis();
  messageNotificationPending = false; messageNotificationActive = false;
  if (voiceRecording) stopVoiceRecording();
  stopVoicePlayback();
  M5Cardputer.Mic.end(); M5Cardputer.Speaker.stop(); M5Cardputer.Speaker.end();
  walkieSocket.disconnect(); walkieConnected = false; walkieInitialized = false; walkieGranted = false;
  if (espNowActive) { esp_now_deinit(); espNowActive = false; }
  WiFi.disconnect(false, false); WiFi.mode(WIFI_OFF);
  currentSsid = ""; networkStatus = "CHARGE MODE";
  setCpuFrequencyMhz(80);
  M5Cardputer.Display.setBrightness(kChargeBrightness);
  chargeSessionStartedAt = millis(); chargeSessionId = esp_random();
  chargeLastLoggedPercent = batteryLevel;
  chargeTrend = ChargeTrend::Waiting; chargePlotCount = 0;
  nextChargePlotAt = millis() + kChargePlotSampleMs;
  screenMode = ScreenMode::Charging;
  appendChargeLog("MODE_ENTER"); addChargePlotPoint();
  renderDirty = true;
}

void exitChargingMode() {
  if (!chargingModeActive) return;
  appendChargeLog("MODE_EXIT");
  chargingModeActive = false;
  inputQuarantined = true;
  setCpuFrequencyMhz(240);
  M5Cardputer.Display.setBrightness(userBrightness());
  M5Cardputer.Speaker.begin(); applyVolumes();
  WiFi.mode(WIFI_STA); WiFi.setAutoReconnect(false); WiFi.persistent(false); WiFi.disconnect(false, false);
  if (kEspNowEnabled) initializeEspNow();
  wifiResumeRequested = true; syncOverride = true; networkStatus = "RESUMING";
  screenMode = ScreenMode::Home; renderDirty = true;
}

void serviceChargingMode() {
  if (!chargingModeActive) return;
  const uint32_t now = millis();
  if (!chargingDimmed && now - lastUserInputAt >= kChargeScreenTimeoutMs) {
    chargingDimmed = true;
    M5Cardputer.Display.setBrightness(kChargeDimBrightness);
  }
  if (static_cast<int32_t>(now - nextChargePlotAt) >= 0) {
    do { nextChargePlotAt += kChargePlotSampleMs; } while (static_cast<int32_t>(now - nextChargePlotAt) >= 0);
    addChargePlotPoint();
  }
  if (batteryLevel != chargeLastLoggedPercent) {
    chargeLastLoggedPercent = batteryLevel; appendChargeLog("PERCENT_CHANGE"); renderDirty = true;
  }
}

void noteServerStage(ServerStage stage, int status, const String &detail) {
  serverStage = stage; serverStageStatus = status; serverStageDetail = detail; serverStageAt = millis();
  if (stage == ServerStage::Ok) serverOkAt = millis();
  renderDirty = true;
}

bool chainFailedWithoutClock = false;

// After a failed TLS connection: was it the network, or TLS? A plain TCP connection answers that.
bool portOpen(const IPAddress &address, uint32_t) {
  // Short: a TLS attempt has just waited its full time, and chat holds the secure slot meanwhile.
  WiFiClient probe;
  if (probe.connect(address, 443, 3000)) { probe.stop(); return true; }
  noteServerStage(ServerStage::Tcp, 0, address.toString() + ":443");
  return false;
}

// Opens a TLS connection to the server, recording which step failed. The certificate chain is
// checked against ISRG Root X1 first; if that fails, the leaf pin is tried, so a device whose
// clock isn't set yet still connects, and a renewed certificate doesn't cut every device off.
bool openServer(WiFiClientSecure &client, uint32_t timeoutMs) {
  if (WiFi.status() != WL_CONNECTED) { noteServerStage(ServerStage::NoWifi, 0, ""); return false; }
  wifiRssi = static_cast<int8_t>(WiFi.RSSI());
  IPAddress address;
  if (!WiFi.hostByName(kApiHost, address)) { noteServerStage(ServerStage::Dns, 0, "no address for supachat.net"); return false; }
  client.setTimeout(35); client.setHandshakeTimeout(20);
  String chainError;
  // Without the date the chain check fails every time; don't pay for it twice a sync.
  if (!(chainFailedWithoutClock && !clockFromNtp)) {
    client.setCACert(kRootCa);
    if (client.connect(kApiHost, 443, timeoutMs)) { tlsChainWorks = true; chainFailedWithoutClock = false; return true; }
    char tlsError[64]{}; client.lastError(tlsError, sizeof(tlsError)); chainError = tlsError;
    client.stop();
    chainFailedWithoutClock = !clockFromNtp;
    if (!portOpen(address, timeoutMs)) return false;
  } else chainError = "chain not tried";
  WiFiClientSecure &pinned = client;
  pinned.setInsecure();
  if (!pinned.connect(kApiHost, 443, timeoutMs)) {
    char tlsError[64]{}; pinned.lastError(tlsError, sizeof(tlsError)); pinned.stop();
    if (portOpen(address, timeoutMs)) noteServerStage(ServerStage::Tls, 0, tlsError[0] ? String(tlsError) : chainError);
    return false;
  }
  if (!pinned.verify(kTlsFingerprint, kApiHost)) {
    pinned.stop();
    noteServerStage(ServerStage::Cert, 0, (clockFromNtp ? "" : "clock not set; ") + chainError);
    return false;
  }
  tlsChainWorks = false;
  serverStageDetail = "via pin; chain: " + (clockFromNtp ? chainError : String("clock not set"));
  return true;
}

bool requestJson(const String &path, const char *method, const String &requestBody, String &responseBody, int &status) {
  if (chargingModeActive) { status = HTTPC_ERROR_CONNECTION_REFUSED; return false; }
  const os::SecureLease lease(os::Priority::Background);
  if (!lease.held) { status = outbox::kStatusConnectionBusy; return false; }  // taken (card sync): not the server's answer
  WiFiClientSecure client;
  if (!openServer(client, kSecureConnectTimeoutMs)) { status = HTTPC_ERROR_CONNECTION_REFUSED; lastHttpStatus = status; return false; }
  const String viaPin = tlsChainWorks ? String() : serverStageDetail.get();
  HTTPClient http; http.setTimeout(35000); http.setReuse(false);
  if (!http.begin(client, String(kApiBase) + path)) return false;
  http.addHeader("Authorization", "Bearer " + deviceToken);
  if (requestBody.length()) http.addHeader("Content-Type", "application/json");
  status = strcmp(method, "GET") == 0 ? http.GET() : http.POST(requestBody);
  if (status < 0) {
    char tlsError[96]{}; const int error = client.lastError(tlsError, sizeof(tlsError));
    Serial.printf("https status=%d tls=%d detail=%s heap=%u\n", status, error, tlsError, ESP.getFreeHeap());
    noteServerStage(ServerStage::Tls, status, String("lost after connect ") + status);
  } else if (status == 401) noteServerStage(ServerStage::Auth, status, "device token refused");
  else if (status >= 200 && status < 300) noteServerStage(ServerStage::Ok, status, viaPin);
  else noteServerStage(ServerStage::Http, status, path.substring(0, 24));
  lastHttpStatus = status;
  if (status > 0) responseBody = http.getString();
  http.end(); return status > 0;
}

bool uploadVoiceClip() {
  const os::SecureLease lease(os::Priority::Foreground, 5000);
  if (!lease.held) return false;
  if (!voiceUploadPending || !voiceSampleCount || WiFi.status() != WL_CONNECTED) return false;
  WiFiClientSecure client;
  if (!openServer(client, kSecureConnectTimeoutMs)) return false;
  HTTPClient http; http.setTimeout(35000); http.setReuse(false);
  if (!http.begin(client, String(kApiBase) + "/api/voice")) return false;
  http.addHeader("Authorization", "Bearer " + deviceToken);
  http.addHeader("Content-Type", "application/octet-stream");
  http.addHeader("X-Room-Id", currentRoomId);
  if (voiceClientId.isEmpty()) voiceClientId = nextClientId();
  http.addHeader("X-Client-Id", voiceClientId); http.addHeader("X-Sample-Rate", String(kVoiceSampleRate));
  int status = -1;
  if (voiceUsesSd && sdReady) {
    File clip = SD.open(kVoiceClipPath, FILE_READ);
    if (clip) { status = http.sendRequest("POST", &clip, voiceSampleCount * 2); clip.close(); }
  } else status = http.POST(reinterpret_cast<uint8_t *>(voiceSamples.data()), voiceSampleCount * 2);
  lastHttpStatus = status;
  http.end();
  if (status != 200 && status != 201) {
    walkieStatus = "CLIP HTTP " + String(status);
    Serial.printf("clip upload status=%d samples=%u sd=%d heap=%u\n", status, voiceSampleCount, voiceUsesSd, ESP.getFreeHeap());
    renderDirty = true; return false;
  }
  voiceUploadPending = false; voiceClientId = ""; walkieStatus = "CLIP SENT"; renderDirty = true; return true;
}

void serviceMorningDownload();
bool downloadVoiceClip(int64_t messageId) {
  const os::SecureLease lease(os::Priority::Foreground, 5000);
  if (!lease.held) return false;
  WiFiClientSecure client;
  if (!openServer(client, kSecureConnectTimeoutMs)) return false;
  HTTPClient http; http.setTimeout(35000); http.setReuse(false);
  if (!http.begin(client, String(kApiBase) + "/api/voice/" + String(messageId) + "/audio")) return false;
  http.addHeader("Authorization", "Bearer " + deviceToken);
  const int status = http.GET(); const int length = http.getSize();
  if (status != 200 || length <= 0 || length > 80000 || length % 2) { http.end(); return false; }
  WiFiClient *stream = http.getStreamPtr();
  int remaining = length;
  while (remaining > 0) {
    if (voicePlaybackCancelled) { http.end(); return false; }
    while (true) {
      if (voicePlaybackCancelled) { http.end(); return false; }
      xSemaphoreTake(stateMutex, portMAX_DELAY); const bool room = incomingAudio.size() < 8; xSemaphoreGive(stateMutex);
      if (room) break;
      vTaskDelay(pdMS_TO_TICKS(10));
    }
    const size_t sampleCount = std::min<size_t>(kVoicePlaybackBlock, remaining / 2);
    std::vector<int16_t> samples(sampleCount);
    const size_t wanted = sampleCount * 2;
    const size_t received = stream->readBytes(reinterpret_cast<uint8_t *>(samples.data()), wanted);
    if (received != wanted) { http.end(); return false; }
    xSemaphoreTake(stateMutex, portMAX_DELAY); incomingAudio.push_back(std::move(samples)); xSemaphoreGive(stateMutex);
    remaining -= received;
  }
  http.end(); return true;
}

String nextClientId() {
  return String(kDeviceId) + "-" + String(bootNonce, HEX) + "-" + String(++clientSequence);
}

// How far a message of this device's has got: on the server, on someone's device, read.
int deliveryRank(const String &state) { return state == "read" ? 3 : state == "delivered" ? 2 : state == "server" || state == "saved" ? 1 : 0; }

void mergeServerMessage(JsonObjectConst object) {
  const String messageRoomId = String(object["conversation_id"] | "");
  // A room switch can happen while an HTTPS sync is in flight. Never merge
  // that stale response into the newly selected room.
  if (messageRoomId.isEmpty() || messageRoomId != currentRoomId) return;
  const int64_t id = object["id"] | 0;
  const String clientId = object["client_id"] | "";
  auto existing = std::find_if(messages.begin(), messages.end(), [&](const ChatMessage &item) {
    return (id > 0 && item.id == id) || (!clientId.isEmpty() && item.clientId == clientId);
  });
  ChatMessage serverMessage;
  serverMessage.roomId = messageRoomId; serverMessage.id = id; serverMessage.clientId = clientId; serverMessage.authorId = String(object["author_id"] | "");
  serverMessage.authorName = String(object["author_name"] | "?"); serverMessage.body = String(object["body"] | "");
  serverMessage.createdAt = object["created_at"] | 0; serverMessage.queued = false; serverMessage.state = "saved";
  serverMessage.voice = String(object["type"] | "text") == "voice";
  if (!object["receipt_state"].isNull()) serverMessage.state = String(object["receipt_state"] | "saved");
  if (!object["reply_to"].isNull()) {
    serverMessage.replyToId = object["reply_to"]["id"] | 0;
    serverMessage.replyAuthor = String(object["reply_to"]["author_name"] | "?");
    serverMessage.replyBody = String(object["reply_to"]["body"] | "");
  }
  for (JsonObjectConst receipt : object["receipts"].as<JsonArrayConst>()) {
    if (String(receipt["user_id"] | "") == kDeviceId) serverMessage.state = String(receipt["state"] | "saved");
  }
  if (existing == messages.end()) {
    const auto position = std::find_if(messages.begin(), messages.end(), [&](const ChatMessage &message) {
      return message.id > 0 && message.id > id;
    });
    messages.insert(position, serverMessage);
  } else {
    // A later copy of the message (a re-sync, a restart) never takes back how far it had got.
    if (existing->authorId == kDeviceId && deliveryRank(existing->state) > deliveryRank(serverMessage.state)) serverMessage.state = existing->state;
    *existing = serverMessage;
  }
  lastServerId = std::max(lastServerId, id); trimHistory(); renderDirty = true;
}

// Sends every due outbox message, whatever room is on screen. Only the server's answer that it has
// the message takes it out of the outbox; a refusal marks it FAILED; anything else retries later.
void sendQueuedMessages() {
  struct Due { String clientId, roomId, body; int64_t replyToId; };
  std::vector<Due> due;
  const uint32_t now = millis();
  xSemaphoreTake(stateMutex, portMAX_DELAY);
  for (const auto &entry : outboxEntries)
    if (entry.state == outbox::State::Sending && outbox::due(now, entry.nextAttemptAt))
      due.push_back({entry.clientId.c_str(), entry.roomId.c_str(), entry.body.c_str(), entry.replyToId});
  xSemaphoreGive(stateMutex);
  for (const auto &item : due) {
    const String payload = "{\"client_id\":\"" + jsonEscape(item.clientId) + "\",\"body\":\"" + jsonEscape(item.body) + "\",\"room_id\":\"" + jsonEscape(item.roomId) + "\"" + (item.replyToId > 0 ? ",\"reply_to_id\":" + String(item.replyToId) : "") + "}";
    String response; int status = 0;
    requestJson("/api/messages", "POST", payload, response, status);
    JsonDocument document;
    const bool parsed = (status == 200 || status == 201) && !deserializeJson(document, response) && !document["message"].isNull();
    if ((status == 200 || status == 201) && !parsed) status = -100;  // An answer we can't read is no proof: try again.
    xSemaphoreTake(stateMutex, portMAX_DELAY);
    auto entry = std::find_if(outboxEntries.begin(), outboxEntries.end(), [&](const outbox::Entry &e) { return item.clientId == e.clientId.c_str(); });
    if (entry != outboxEntries.end()) {
      if (parsed) {
        outboxEntries.erase(entry);
        mergeServerMessage(document["message"].as<JsonObjectConst>());  // Only lands if its room is on screen.
        saveHistoryLocked();
      } else {
        outbox::recordAttempt(*entry, status, millis());
        setMessageStateLocked(item.clientId, outboxStateName(*entry));
        Serial.printf("outbox %s status=%d attempts=%u state=%s\n", item.clientId.c_str(), status, entry->attempts, outboxStateName(*entry).c_str());
      }
      saveOutboxLocked();
    }
    xSemaphoreGive(stateMutex);
    // No connection at all (taken, no Wi-Fi, no server): the rest wait too. An error answer about this message
    // doesn't hold the others back.
    if (!parsed && (status <= 0 || status == outbox::kStatusConnectionBusy)) break;
  }
}

// Enter on a FAILED message of this device's sends it again.
bool retryFailedMessage(const String &clientId) {
  bool found = false;
  xSemaphoreTake(stateMutex, portMAX_DELAY);
  if (outbox::Entry *entry = findOutboxLocked(clientId)) {
    if (entry->state == outbox::State::Failed) { outbox::retry(*entry, millis()); setMessageStateLocked(clientId, "queued"); saveOutboxLocked(); found = true; }
  }
  xSemaphoreGive(stateMutex);
  if (found) syncOverride = true;
  return found;
}

void postReadReceipt(int64_t messageId) {
  String response; int status = 0;
  requestJson("/api/receipts", "POST", "{\"message_id\":" + String(messageId) + ",\"state\":\"read\"}", response, status);
}

void recordSyncError(const char *kind, const String &detail, int status, size_t responseBytes, bool initial) {
  lastSyncError = kind;
  lastSyncDetail = detail;
  lastSyncErrorRoom = currentRoomId;
  lastSyncErrorHttpStatus = status;
  lastSyncResponseBytes = responseBytes;
  lastSyncErrorHeap = ESP.getFreeHeap();
  lastSyncErrorAt = millis();
  lastSyncErrorInitial = initial;
  renderDirty = true;
}

// Each first sync rewrites the room's archive, so reboots can't grow it.
bool archiveStarted = false;
void archiveMessage(JsonObjectConst object, bool startOver) {
  if (!sdReady) return;
  const String path = String("/supachat-archive-") + currentRoomId + ".tsv";
  if (startOver) { SD.remove(path); archiveStarted = true; }
  File file = SD.open(path, FILE_APPEND);
  if (!file) return;
  file.printf("%lld\t%s\t%s\t%s\t%s\t%lld\n", static_cast<long long>(object["id"] | 0LL), object["client_id"] | "", object["author_id"] | "",
              object["author_name"] | "", cleanField(String(object["body"] | "")).c_str(), static_cast<long long>(object["created_at"] | 0LL));
  file.close();
}

void synchronize() {
  String roomsResponse; int roomsStatus = 0;
  if (requestJson("/api/rooms", "GET", "", roomsResponse, roomsStatus) && roomsStatus == 200) {
    JsonDocument roomDocument;
    const DeserializationError roomJsonError = deserializeJson(roomDocument, roomsResponse);
    if (!roomJsonError) {
      std::vector<ChatRoom> nextRooms;
      for (JsonObjectConst object : roomDocument["rooms"].as<JsonArrayConst>()) {
        const String id = String(object["id"] | ""); const int64_t latest = object["latest_message_id"] | 0;
        int64_t seen = latest;
        {
          ListsLock lists;
          auto previous = std::find_if(rooms.begin(), rooms.end(), [&](const ChatRoom &room) { return room.id == id; });
          if (previous != rooms.end()) seen = previous->seenMessageId;
        }
        nextRooms.push_back({id, String(object["name"] | "Room"), String(object["group_id"] | ""),
          String(object["group_name"] | ""), String(object["default_language"] | "en"), latest, seen});
      }
      {
        ListsLock lists;
        rooms = std::move(nextRooms); roomsInitialized = true;
        auto active = std::find_if(rooms.begin(), rooms.end(), [&](const ChatRoom &room) { return room.id == currentRoomId; });
        if (active == rooms.end() && !rooms.empty()) { currentRoomId = rooms[0].id; currentRoomName = rooms[0].name; }
        else if (active != rooms.end()) currentRoomName = active->name;
      }
      applyEffectiveLanguage();
    } else {
      recordSyncError("ROOM JSON", roomJsonError.c_str(), roomsStatus, roomsResponse.length(), !initialSyncComplete);
    }
  }
  sendQueuedMessages();
  String response; int status = 0;
  // Initial hydration walks backward from the newest page. Each response is
  // discarded before the next page so TLS, String, and JSON storage never need
  // to coexist with an entire 100-message history payload.
  const bool hydratingHistory = !initialSyncComplete;
  const String requestedRoomId = currentRoomId;
  const int64_t syncAfter = hydratingHistory ? 0 : lastServerId;
  const size_t syncLimit = hydratingHistory ? kHistoryPageLimit : kSyncBatchLimit;
  const String path = "/api/device/sync?after=" + String(syncAfter) + "&receipts_after=" + String(lastReceiptAt)
      + "&limit=" + String(syncLimit) + "&wait=0&room=" + requestedRoomId
      + (hydratingHistory ? "&before=" + String(historyBeforeId) : "");
  if (!requestJson(path, "GET", "", response, status)) {
    networkStatus = "SYNC IO " + String(status);
    recordSyncError("SYNC IO", String(status), status, response.length(), !initialSyncComplete);
    Serial.printf("sync transport error=%d bytes=%u heap=%u\n", status, response.length(), lastSyncErrorHeap); return;
  }
  if (status != 200) {
    networkStatus = "SYNC HTTP " + String(status);
    recordSyncError("SYNC HTTP", String(status), status, response.length(), !initialSyncComplete);
    Serial.printf("sync http status=%d bytes=%u heap=%u\n", status, response.length(), lastSyncErrorHeap); return;
  }
  if (currentRoomId != requestedRoomId) return;
  // ArduinoJson treats String input as read-only and duplicates every parsed
  // string. The mutable buffer selects zero-copy mode within each bounded page.
  JsonDocument document;
  const DeserializationError jsonError = response.isEmpty()
      ? DeserializationError(DeserializationError::EmptyInput)
      : deserializeJson(document, &response[0], response.length());
  if (jsonError) {
    networkStatus = jsonError == DeserializationError::NoMemory ? "JSON MEMORY" : "BAD JSON";
    recordSyncError(networkStatus.get().c_str(), jsonError.c_str(), status, response.length(), !initialSyncComplete);
    Serial.printf("sync json error=%s bytes=%u heap=%u\n", jsonError.c_str(), response.length(), lastSyncErrorHeap);
    return;
  }
  std::vector<int64_t> newlyRead;
  const JsonArrayConst pageMessages = document["messages"].as<JsonArrayConst>();
  const size_t pageMessageCount = pageMessages.size();
  const bool historyHasMore = hydratingHistory && (document["history"]["has_more"] | false);
  const int64_t nextHistoryBefore = hydratingHistory ? (document["history"]["next_before"] | 0) : 0;
  xSemaphoreTake(stateMutex, portMAX_DELAY);
  for (JsonObjectConst object : pageMessages) {
    const bool incoming = String(object["author_id"] | "") != kDeviceId;
    // RAM keeps the newest messages; older history pages go straight to the card.
    if (hydratingHistory && messages.size() >= kRamMessageLimit) archiveMessage(object, !archiveStarted);
    else mergeServerMessage(object);
    if (incoming) newlyRead.push_back(object["id"] | 0);
  }
  for (JsonObjectConst receipt : document["receipts"].as<JsonArrayConst>()) {
    const int64_t messageId = receipt["message_id"] | 0;
    const int64_t updatedAt = receipt["updated_at"] | 0;
    lastReceiptAt = std::max(lastReceiptAt, updatedAt);
    auto item = std::find_if(messages.begin(), messages.end(), [&](const ChatMessage &message) { return message.id == messageId; });
    if (item == messages.end()) continue;
    const String receiptState = String(receipt["state"] | "");
    if (String(receipt["user_id"] | "") == kDeviceId) { if (item->authorId != kDeviceId) item->state = receiptState; }
    // Someone else's receipt on a message of ours: it reached their device, or they read it.
    else if (item->authorId == kDeviceId && deliveryRank(receiptState) > deliveryRank(item->state)) item->state = receiptState;
  }
  saveHistoryLocked(); xSemaphoreGive(stateMutex);
  // Initial history hydration is silent. Only messages arriving after the
  // current room is fully loaded are notifications.
  if (!hydratingHistory && !newlyRead.empty()) messageNotificationPending = true;
  document.clear(); response = "";
  // Backfill is historical state, not a stream of newly observed messages.
  // The server already records delivery; avoid opening up to 100 extra TLS
  // sessions just to mark old pages read.
  if (!hydratingHistory) for (const int64_t id : newlyRead) if (id > 0) postReadReceipt(id);
  if (hydratingHistory) {
    historyHydratedCount += pageMessageCount;
    if (historyHasMore && nextHistoryBefore > 0 && pageMessageCount > 0 && historyHydratedCount < kHistoryLimit) {
      historyBeforeId = nextHistoryBefore;
      networkStatus = "HISTORY " + String(historyHydratedCount);
      renderDirty = true;
      return;
    }
    historyBeforeId = 0;
    historyHydratedCount = 0;
  }
  networkStatus = "SYNCED"; renderDirty = true;
  initialSyncComplete = true;
  archiveStarted = false;
  {
    ListsLock lists;
    auto activeRoom = std::find_if(rooms.begin(), rooms.end(), [&](const ChatRoom &room) { return room.id == currentRoomId; });
    if (activeRoom != rooms.end()) activeRoom->seenMessageId = std::max(activeRoom->latestMessageId, lastServerId);
  }
}

// Which way a typed message travels right now. ONLINE: through the server, to everyone in the
// room. NEARBY: by ESP-NOW only, to devices in radio range on the same channel, until the server
// is back. Until v0.57 nothing on screen said which, so a device that had lost the server looked
// the same as one that hadn't.
enum class LinkMode : uint8_t { Starting, Online, Nearby, Offline };
LinkMode linkMode() {
  const bool fresh = serverOkAt && millis() - serverOkAt < kOnlineFreshMs;
  if (!localOnlyMode && fresh && WiFi.status() == WL_CONNECTED) return LinkMode::Online;
  if (!kEspNowEnabled || !meshReady || chargingModeActive) return serverStage == ServerStage::Unknown ? LinkMode::Starting : LinkMode::Offline;
  if (!localOnlyMode && serverStage == ServerStage::Unknown && millis() < 90000) return LinkMode::Starting;
  return LinkMode::Nearby;
}
const char *linkModeWord(LinkMode mode) {
  switch (mode) {
    case LinkMode::Online: return uiText("ONLINE", "EN LIGNE");
    case LinkMode::Nearby: return uiText("NEARBY", "PROXIMITE");
    case LinkMode::Offline: return uiText("OFFLINE", "HORS LIGNE");
    default: return nullptr;
  }
}
String serverStageText() {
  switch (serverStage) {
    case ServerStage::NoWifi: return uiText("NO WI-FI", "PAS DE WI-FI");
    case ServerStage::Dns: return uiText("DNS FAILED", "ECHEC DNS");
    case ServerStage::Tcp: return uiText("PORT 443 BLOCKED", "PORT 443 BLOQUE");
    case ServerStage::Tls: return uiText("TLS FAILED", "ECHEC TLS");
    case ServerStage::Cert: return uiText("CERT REJECTED", "CERTIFICAT REFUSE");
    case ServerStage::Auth: return uiText("LOGIN REFUSED", "CONNEXION REFUSEE");
    case ServerStage::Http: return String(uiText("SERVER HTTP ", "SERVEUR HTTP ")) + serverStageStatus;
    case ServerStage::Ok: return uiText("SERVER OK", "SERVEUR OK");
    default: return uiText("NOT TRIED YET", "PAS ENCORE ESSAYE");
  }
}

// Modem sleep saves power but leaves the radio deaf between the access point's beacons, and
// ESP-NOW packets that arrive then are lost. The radio stays awake whenever ESP-NOW is how
// messages travel (no server) and while the walkie is open.
void applyRadioSleep() {
  if (WiFi.status() != WL_CONNECTED) return;
  const bool awake = linkMode() != LinkMode::Online || screenMode == ScreenMode::Walkie || screenMode == ScreenMode::Remote;
  if (awake == radioAwake) return;
  WiFi.setSleep(!awake); radioAwake = awake;
  Serial.printf("radio sleep %s\n", awake ? "off" : "on");
}

void networkTask(void *) {
  os::bindTask(os::Owner::Chat);
  uint32_t lastReconcileAt = millis();
  uint32_t nextWifiAttempt = 0, wifiRetryMs = 0, syncBackoffMs = 0;
  for (;;) {
    try {
#ifdef SUPACHAT_NO_RADIO
    if (!os::bootSettled()) os::setBoot(os::Boot::NoNetwork);
    vTaskDelay(pdMS_TO_TICKS(1000)); continue;
#endif
    if (foxScanRequested) { foxScanRequested = false; collectFoxPlacePrint(); continue; }
    if (chatShrunk && !mediaOwnsRadio()) {
      xSemaphoreTake(stateMutex, portMAX_DELAY);
      messages.clear(); loadHistory(); chatShrunk = false; renderDirty = true;
      xSemaphoreGive(stateMutex);
    }
    if (chargingModeActive) { vTaskDelay(pdMS_TO_TICKS(1000)); continue; }
    if (radioOffWanted || sleepRadioOff) {
      if (!radioIsOff) {
        if (espNowActive) { esp_now_deinit(); espNowActive = false; }
        WiFi.disconnect(true, false); WiFi.mode(WIFI_OFF);
        currentSsid = ""; networkStatus = "RADIO OFF"; renderDirty = true;
        radioIsOff = true;
      }
      vTaskDelay(pdMS_TO_TICKS(200)); continue;
    }
    if (radioIsOff) {
      WiFi.mode(WIFI_STA); WiFi.setAutoReconnect(false); WiFi.persistent(false);
      if (kEspNowEnabled) initializeEspNow();
      radioIsOff = false; wifiResumeRequested = true;
    }
    if (manualWifiMode) { networkTaskParked = true; vTaskDelay(pdMS_TO_TICKS(100)); continue; }
    networkTaskParked = false;
    if (!localOnlyMode) servicePlaceScan();
    else if (placeScanWanted) placeScanWanted = false;  // local mode keeps the radio to ESP-NOW
    if (localOnlyMode) {
      if (WiFi.status() == WL_CONNECTED) WiFi.disconnect(false, false);
      if (currentSsid.length() || networkStatus != "ESPNOW LOCAL") {
        currentSsid = ""; networkStatus = "ESPNOW LOCAL"; renderDirty = true;
      }
      vTaskDelay(pdMS_TO_TICKS(250)); continue;
    }
    if (wifiResumeRequested) { wifiResumeRequested = false; nextWifiAttempt = 0; wifiRetryMs = 0; syncBackoffMs = 0; }
    const uint32_t now = millis();
    if (WiFi.status() != WL_CONNECTED && now < nextWifiAttempt) { vTaskDelay(pdMS_TO_TICKS(250)); continue; }
    if (WiFi.status() != WL_CONNECTED) wifiWasJoined = false;
    if (!connectKnownWifi()) {
      noteServerStage(ServerStage::NoWifi, 0, "");
      if (!os::bootSettled()) os::setBoot(os::Boot::NoNetwork);
      // Scanning costs battery and blocks ESP-NOW's channel, so away from known networks it slows down.
      wifiRetryMs = std::min<uint32_t>(wifiRetryMs ? wifiRetryMs * 2 : kWifiRetryMs, kWifiRetryMaxMs);
      nextWifiAttempt = millis() + wifiRetryMs; vTaskDelay(pdMS_TO_TICKS(500)); continue;
    }
    wifiRetryMs = 0;
    applyRadioSleep();
    if (os::boot() == os::Boot::Joining) os::setBoot(os::Boot::Syncing);
    const bool firstAsk = !ntpAttempted;
    ensureTime();
    if (firstAsk) clockAskWanted = false;  // that was the ask
    // Back on Wi-Fi with a clock that isn't fresh: ask the time servers now, not at SNTP's next hourly poll.
    if ((!wifiWasJoined && !firstAsk && clockTier() != clocktrust::Tier::Synced) || (clockAskWanted && !firstAsk)) {
      clockAskWanted = false; Serial.println("CLOCK asking the time servers again"); sntp_restart();
    }
    wifiWasJoined = true;
    if (localBlackout() && !syncOverride) {
      networkStatus = "BLACKOUT 22-06"; currentSsid = ""; renderDirty = true;
      WiFi.disconnect(true, false); nextWifiAttempt = millis() + 60000;
      vTaskDelay(pdMS_TO_TICKS(1000)); continue;
    }
    if (voiceDownloadRequestedId > 0) {
      const int64_t messageId = voiceDownloadRequestedId; voiceDownloadRequestedId = 0;
      voicePlaybackCancelled = false; voiceDownloadActive = true; voicePlayingMessageId = messageId;
      walkieStatus = "LOADING"; renderDirty = true;
      const bool loaded = downloadVoiceClip(messageId); voiceDownloadActive = false;
      if (!loaded && !voicePlaybackCancelled) { voicePlayingMessageId = 0; walkieStatus = "PLAY FAILED"; renderDirty = true; }
    }
    // Chat waits while the player is on, and while the walkie socket holds the secure slot.
    // It catches up the moment there is room: one more secure connection doesn't fit beside the player.
    if (mediaOwnsRadio() || os::secureHeld() || !os::secureFits()) {
      if (!os::bootSettled() && !os::secureFits()) os::setBoot(os::Boot::ServerDown);
      if (!mediaOwnsRadio() && !os::secureHeld()) networkStatus = "CHAT WAITS";
      // Why chat can't reach the server, every 10 s on USB: the RAM picture (free, largest block, each app's use).
      static uint32_t lastWaitLogAt = 0;
      if (millis() - lastWaitLogAt >= 10000) {
        lastWaitLogAt = millis();
        char picture[400]; os::snapshot(picture, sizeof picture);
        Serial.printf("CHAT WAITS media=%d held=%d fits=%d %s\n", mediaOwnsRadio(), os::secureHeld(), os::secureFits(), picture);
      }
      renderDirty = true; vTaskDelay(pdMS_TO_TICKS(500)); continue;
    }
    const bool hadSynced = initialSyncComplete;
    synchronize();
    if (!os::bootSettled()) {
      if (initialSyncComplete && !hadSynced) os::setBoot(os::Boot::Ready);
      else if (networkStatus.startsWith("SYNC ") || networkStatus.startsWith("ROOM ")) os::setBoot(os::Boot::ServerDown);
    }
    os::setState(os::Owner::Chat, screenMode == ScreenMode::Chat ? os::AppState::Foreground : os::AppState::Background);
    if (voiceUploadPending && !localReplayActive) uploadVoiceClip();
    serviceMorningDownload();
    if (syncOverride) syncOverride = false;
    // Blocks freed past the ledger's hooks (libc's own frees) would otherwise count against chat for good.
    if (millis() - lastReconcileAt > kChatReconcileMs) { lastReconcileAt = millis(); os::reconcile(os::Owner::Chat); }
    vTaskDelay(pdMS_TO_TICKS(kSyncPollMs));
    // A network that won't reach the server (a captive portal, no internet) isn't hammered.
    if (networkStatus.startsWith("SYNC ") && !networkStatus.startsWith("SYNCED") || networkStatus.startsWith("ROOM ")) {
      syncBackoffMs = std::min<uint32_t>(syncBackoffMs ? syncBackoffMs * 2 : 6000, kSyncBackoffMaxMs);
      for (uint32_t waited = 0; waited < syncBackoffMs && !syncOverride && !manualWifiMode && !wifiResumeRequested; waited += 250) vTaskDelay(pdMS_TO_TICKS(250));
    } else syncBackoffMs = 0;
    } catch (const std::bad_alloc &) {
      // Chat ran out. Everything since the last good state is dropped, and it starts over.
      if (stateMutex) xSemaphoreGive(stateMutex);
      os::recordFault(os::Owner::Chat, "out of memory, restarted");
      os::setState(os::Owner::Chat, os::AppState::Starting);
      if (!os::bootSettled()) os::setBoot(os::Boot::ServerDown);
      renderDirty = true;
      vTaskDelay(pdMS_TO_TICKS(kSyncPollMs));
    }
  }
}

void walkieTask(void *) {
  os::bindTask(os::Owner::Chat);
  bool holdsLease = false;
  for (;;) {
    try {
#ifdef SUPACHAT_NO_RADIO
    vTaskDelay(pdMS_TO_TICKS(1000)); continue;
#endif
    if (chargingModeActive) { vTaskDelay(pdMS_TO_TICKS(1000)); continue; }
    // The socket and its secure slot exist only while the walkie screen is on.
    if (mediaOwnsRadio() || screenMode != ScreenMode::Walkie) {
      if (walkieInitialized) { walkieSocket.disconnect(); walkieInitialized = false; walkieConnected = false; }
      if (holdsLease) { os::releaseSecure(); holdsLease = false; }
      vTaskDelay(pdMS_TO_TICKS(100)); continue;
    }
    if (WiFi.status() == WL_CONNECTED && timeKnown && initialSyncComplete) {
      if (!holdsLease && !(holdsLease = os::acquireSecure(os::Priority::Foreground, 500))) { walkieStatus = "WAITING FOR RAM"; renderDirty = true; continue; }
      if (!walkieInitialized) {
        walkieHeaders = "Authorization: Bearer " + deviceToken + "\r\n";
        walkieSocket.setExtraHeaders(walkieHeaders.c_str()); walkieSocket.onEvent(onWalkieEvent); walkieSocket.setReconnectInterval(2000);
        const String walkiePath = "/walkie?room=" + currentRoomId;
        // The same trust as chat's last good connection: the chain when that worked, else the pin.
        if (tlsChainWorks) walkieSocket.beginSslWithCA(kApiHost, 443, walkiePath.c_str(), kRootCa);
        else walkieSocket.beginSSL(kApiHost, 443, walkiePath.c_str(), kTlsFingerprint);
        walkieInitialized = true;
      }
      walkieSocket.loop();
    }
    vTaskDelay(pdMS_TO_TICKS(10));
    } catch (const std::bad_alloc &) {
      if (stateMutex) xSemaphoreGive(stateMutex);
      os::recordFault(os::Owner::Chat, "walkie out of memory");
      walkieSocket.disconnect(); walkieInitialized = false; walkieConnected = false;
      if (holdsLease) { os::releaseSecure(); holdsLease = false; }
      vTaskDelay(pdMS_TO_TICKS(1000));
    }
  }
}

void drawHeader(const char *title) {
  auto &display = uiCanvas;
  display.fillRect(0, 0, 240, 20, TFT_DARKGREEN);
  display.setTextColor(TFT_WHITE, TFT_DARKGREEN); display.setTextSize(1); display.setCursor(5, 6); display.print(title);
  if (strcmp(title, "FAMLY") == 0) { display.setCursor(40, 6); display.print(easternClockText()); }
  if (!keyboardReady) { display.setTextColor(TFT_RED, TFT_DARKGREEN); display.setCursor(88, 6); display.print("K!"); }
  if (screenMode != ScreenMode::Charging && screenMode != ScreenMode::ChargingConfirm) {
    const LinkMode mode = linkMode();
    const char *word = linkModeWord(mode);
    display.setTextColor(mode == LinkMode::Online ? TFT_WHITE : mode == LinkMode::Nearby ? TFT_YELLOW : mode == LinkMode::Offline ? TFT_ORANGE : TFT_LIGHTGREY, TFT_DARKGREEN);
    // The Wi-Fi screens report their own progress (SCANNING, JOINING, SAVED, FAILED) here.
    const bool wifiScreen = screenMode == ScreenMode::Networks || screenMode == ScreenMode::NetworkPassword;
    if (wifiScreen) display.setTextColor(TFT_WHITE, TFT_DARKGREEN);
    display.setCursor(106, 6); display.print(word && !wifiScreen ? String(word) : networkStatus.substring(0, 10));
    display.setTextColor(TFT_WHITE, TFT_DARKGREEN);
  }
  if (screenMode != ScreenMode::Charging) {
    const String batteryText = batteryLevel < 0 ? String("?%") : String(batteryLevel) + "%";
    display.setTextSize(1); display.setTextColor(TFT_WHITE, TFT_DARKGREEN);
    display.setCursor(237 - static_cast<int>(batteryText.length()) * 6, 6);
    display.print(batteryText); display.setTextSize(1);
  }
  if (externalPowerDetected && screenMode != ScreenMode::Charging && screenMode != ScreenMode::ChargingConfirm) {
    display.fillTriangle(199, 2, 194, 10, 199, 10, TFT_YELLOW);
    display.fillTriangle(197, 8, 203, 8, 196, 18, TFT_YELLOW);
  }
}

// Screen time's warnings take the whole header for a while, over every app. Drawn last, after a
// screen's own additions to its header, such as chat's room names.
void drawWarningBanner() {
  if (bannerWarning == clockapps::Warning::None) return;
  auto &display = uiCanvas;
  const bool one = bannerWarning == clockapps::Warning::OneMinute;
  const uint16_t background = one ? TFT_RED : TFT_YELLOW;
  // The school-night warning takes turns between its two halves, each at x2.
  const char *text = bannerWarning == clockapps::Warning::SchoolNight
      ? (millis() / 2500 % 2 == 0 ? uiText("SCHOOL NIGHT", "SOIR D'ECOLE") : uiText("BOOK STOPS AT 21:30", "LIVRE: ARRET 21:30"))
      : one ? uiText("SCREEN: 1 MIN LEFT", "ECRAN: ENCORE 1 MIN") : uiText("SCREEN: 5 MIN LEFT", "ECRAN: ENCORE 5 MIN");
  display.fillRect(0, 0, 240, 20, background); display.setTextSize(2);
  display.setTextColor(one ? TFT_WHITE : TFT_BLACK, background);
  display.setCursor((240 - static_cast<int>(strlen(text)) * 12) / 2, 2); display.print(text); display.setTextSize(1);
}

size_t utf8CharacterCount(const String &text);
String utf8Tail(const String &text, size_t maximumCharacters);
String utf8Head(const String &text, size_t maximumCharacters);
void printFont0Text(const String &text);
void printChatText(const String &text);
void drawEmoji(int kind, int x, int y, uint32_t background);

// Ticks drawn with lines, not a font: Font0 has no check mark that reads at this size.
void drawMessageMark(int8_t mark, int y) {
  if (mark < 0) return;
  auto &display = uiCanvas;
  auto tick = [&](int x, uint16_t colour) {
    display.drawLine(x, y + 5, x + 2, y + 8, colour); display.drawLine(x, y + 6, x + 2, y + 9, colour);
    display.drawLine(x + 2, y + 8, x + 6, y + 1, colour); display.drawLine(x + 2, y + 9, x + 6, y + 2, colour);
  };
  switch (mark) {
    case MarkSending:  // A small clock: waiting. Three dots read as text cut short.
      display.drawCircle(232, y + 5, 4, TFT_LIGHTGREY); display.drawFastVLine(232, y + 2, 4, TFT_LIGHTGREY); display.drawFastHLine(232, y + 5, 3, TFT_LIGHTGREY); break;
    case MarkHeardNearby: tick(230, TFT_YELLOW); break;
    case MarkOnServer: tick(230, TFT_LIGHTGREY); break;
    case MarkDelivered: tick(227, TFT_LIGHTGREY); tick(232, TFT_LIGHTGREY); break;
    case MarkRead: tick(227, TFT_CYAN); tick(232, TFT_CYAN); break;
    case MarkFailed: display.fillRect(232, y, 3, 7, TFT_RED); display.fillRect(232, y + 9, 3, 3, TFT_RED); break;
  }
}

void drawChat() {
  auto &display = uiCanvas; display.fillScreen(TFT_BLACK); drawHeader("");
  bool leftNew = false, rightNew = false;
  {
    ListsLock lists;
    const String activeId = currentRoomId.get();
    int activeIndex = -1; for (int index = 0; index < static_cast<int>(rooms.size()); index++) if (rooms[index].id == activeId) activeIndex = index;
    const int leftIndex = rooms.size() > 1 && activeIndex >= 0 ? (activeIndex - 1 + rooms.size()) % rooms.size() : -1;
    const int rightIndex = rooms.size() > 1 && activeIndex >= 0 ? (activeIndex + 1) % rooms.size() : -1;
    leftNew = leftIndex >= 0 && rooms[leftIndex].latestMessageId > rooms[leftIndex].seenMessageId;
    rightNew = rightIndex >= 0 && rooms[rightIndex].latestMessageId > rooms[rightIndex].seenMessageId;
  }
  display.setTextSize(1); display.setTextColor(leftNew ? TFT_YELLOW : TFT_DARKGREY, TFT_DARKGREEN); display.setCursor(4, 6); display.print(leftNew ? "<*" : "< ");
  const String roomTitle = currentRoomName.substring(0, 10); display.setTextColor(TFT_WHITE, TFT_DARKGREEN); display.setCursor(50 - roomTitle.length() * 3, 6); display.print(roomTitle);
  display.setTextColor(rightNew ? TFT_YELLOW : TFT_DARKGREY, TFT_DARKGREEN); display.setCursor(91, 6); display.print(rightNew ? "*>" : " >");
  xSemaphoreTake(stateMutex, portMAX_DELAY);
  // Up once selects the newest message (since v0.57; before, the newest couldn't be selected), and
  // each Up after that one older, scrolling the list with it.
  const int end = std::max(0, static_cast<int>(messages.size()) - std::max(0, static_cast<int>(historyOffset) - 1));
  const int first = std::max(0, end - 10);
  std::vector<ChatLine> lines;
  lines.reserve(10);
  // Large type (reading mode): 2x Font0, 19 characters a row and 20 px a line; normally 1.5x, 25 and 17.
  const float chatScale = readingMode ? 2.0f : 1.5f;
  const int chatRowChars = readingMode ? 18 : 25, chatLineHeight = readingMode ? 20 : 17;
  for (int index = first; index < end; index++) {
    const auto &message = messages[index];
    const bool mine = message.authorId == kDeviceId;
    const bool notice = message.authorId == kNoticeAuthor;
    const uint32_t colour = notice ? 0xFF5CF0 : participantColour(message.authorId, message.authorName);  // RGB888, as participantColour
    const String sender = (message.authorName.isEmpty() ? message.authorId : message.authorName).substring(0, 12);
    String text = message.voice ? String("[voice message]") : message.body;
    bool firstChunk = true;
    while (!text.isEmpty()) {
      const int width = firstChunk ? std::max(6, chatRowChars - 2 - static_cast<int>(sender.length())) : chatRowChars;
      int split = text.length() <= width ? text.length() : text.lastIndexOf(' ', width);
      if (split < 6) split = std::min(width, static_cast<int>(text.length()));
      String line = text.substring(0, split);
      text = text.substring(split);
      while (text.startsWith(" ")) text.remove(0, 1);
      lines.push_back({line, sender, colour, mine, firstChunk, historyOffset > 0 && index == end - 1, -1, notice});
      firstChunk = false;
    }
    if (mine && !lines.empty()) {
      const String &state = message.state;
      lines.back().mark = state == "failed" ? MarkFailed : state == "heard" ? MarkHeardNearby : message.queued ? MarkSending
          : state == "read" ? MarkRead : state == "delivered" ? MarkDelivered : MarkOnServer;
    }
  }
  // The hint over the composer: what a selected unsent message needs, a notice, or how many are unsent.
  String hint; uint16_t hintColour = TFT_RED;
  const int selectedIndex = static_cast<int>(messages.size()) - static_cast<int>(historyOffset);
  size_t failedCount = 0;
  for (const auto &entry : outboxEntries) failedCount += entry.state == outbox::State::Failed;
  if (historyOffset > 0 && selectedIndex >= 0 && selectedIndex < static_cast<int>(messages.size()) && messages[selectedIndex].state == "failed") {
    const outbox::Entry *entry = findOutboxLocked(messages[selectedIndex].clientId);
    hint = String(uiText("NOT SENT (", "NON ENVOYE (")) + (entry ? entry->lastStatus : 0) + uiText("). ENTER TO RETRY", "). ENTER: REESSAYER");
  } else if (chatNoticeAt) { hint = chatNotice.get(); hintColour = TFT_YELLOW; }
  else if (failedCount) hint = String(failedCount) + uiText(" NOT SENT. FN+UP, ENTER: RETRY", " NON ENVOYES. FN+HAUT PUIS ENTER");
  int firstLine = static_cast<int>(lines.size());
  int usedHeight = 0;
  while (firstLine > 0) {
    if (usedHeight + chatLineHeight > 82) break;
    usedHeight += chatLineHeight; firstLine--;
  }
  // Never show an orphaned body whose sender prefix was clipped by the viewport.
  if (firstLine < static_cast<int>(lines.size()) && !lines[firstLine].showSender) {
    // That line was wrapped with no room for "Name: " in front of it: cut it to fit after the name.
    ChatLine &line = lines[firstLine];
    line.showSender = true;
    const int room = std::max(4, chatRowChars - static_cast<int>(utf8CharacterCount(line.sender)) - 2);
    if (static_cast<int>(utf8CharacterCount(line.text)) > room) line.text = utf8Head(line.text, room - 1) + "~";
  }
  int y = 24;
  for (int index = firstLine; index < static_cast<int>(lines.size()); index++) {
    // Font0 stores CP437 bitmaps; map UTF-8 accents to their actual glyph slots.
    display.setFont(&fonts::Font0); display.setTextSize(chatScale);
    const String prefix = lines[index].showSender ? lines[index].sender + ": " : "";
    // Our lines leave 12 px at the right for the delivery mark.
    const int x = lines[index].mine ? std::max(3, 225 - display.textWidth(prefix + lines[index].text)) : 3;
    const uint32_t lineBackground = lines[index].selected ? 0x18C3 : TFT_BLACK;
    if (lines[index].selected) display.fillRoundRect(std::max(1, x - 2), y - 2, std::min(238 - x, display.textWidth(prefix + lines[index].text) + 5), chatLineHeight - 2, 2, lineBackground);
    display.setCursor(x, y);
    if (lines[index].showSender) {
      display.setTextColor(lines[index].colour, lineBackground); printFont0Text(lines[index].sender);
      display.setTextColor(TFT_WHITE, lineBackground); display.print(": ");
    } else display.setTextColor(TFT_WHITE, lineBackground);
    if (lines[index].notice) display.setTextColor(TFT_CYAN, lineBackground);
    printChatText(lines[index].text);
    drawMessageMark(lines[index].mark, y);
    y += chatLineHeight;
  }
  xSemaphoreGive(stateMutex);
  display.setFont(&fonts::Font0);
  display.drawFastHLine(0, 106, 240, TFT_DARKGREY);
  display.setTextSize(1);
  const bool twoLines = replyToMessageId > 0 || hint.length();
  if (replyToMessageId > 0) { display.setTextColor(TFT_CYAN, TFT_BLACK); display.setCursor(3, 109); display.print(uiText("REPLY ", "REPONDRE ")); printFont0Text(replyToAuthor.substring(0, 15)); }
  else if (hint.length()) { display.setTextColor(hintColour, TFT_BLACK); display.setCursor(3, 109); display.print(hint.substring(0, 39)); }
  display.setTextColor(TFT_YELLOW, TFT_BLACK); display.setCursor(3, twoLines ? 120 : 112); display.print("> ");
  display.setTextColor(TFT_WHITE, TFT_BLACK); printFont0Text(utf8Tail(draft, twoLines ? 27 : 34));
  // A dead key waiting for its letter shows as its accent, in yellow; an empty French composer says where the keys are.
  if (frenchTypist.pending != frkb::Dead::None) { display.setTextColor(TFT_YELLOW, TFT_BLACK); printFont0Text(frkb::deadText(frenchTypist.pending)); }
  else if (frenchUi && draft.isEmpty()) { display.setTextColor(TFT_DARKGREY, TFT_BLACK); display.print("TAB: TOUCHES"); }
  display.setTextColor(TFT_DARKGREY, TFT_BLACK); display.setCursor(198, 126); display.printf("%d/140", utf8CharacterCount(draft));
}

const char *kMenuItemsEn[] = {"BACK TO CHAT", "ROOMS", "SYNC NOW", "VOICE MESSAGES", "WALKIE-TALKIE", "EMOJI RECIPES", "FOX FINDING"};
const char *kMenuItemsFr[] = {"RETOUR CHAT", "SALONS", "SYNCHRO", "MESSAGES VOCAUX", "WALKIE-TALKIE", "RECETTES EMOJI", "CHASSE AU RENARD"};
constexpr int kMenuItemCount = sizeof(kMenuItemsEn) / sizeof(kMenuItemsEn[0]);
void drawMenu() {
  auto &display = uiCanvas; display.fillScreen(TFT_BLACK); drawHeader("MENU");
  display.setTextSize(1);
  for (int row = 0; row < kMenuItemCount; row++) {
    const int y = 21 + row * 14; const bool selected = row == menuSelection;
    display.fillRoundRect(6, y, 228, 12, 3, selected ? TFT_GREEN : TFT_DARKGREY);
    display.setTextColor(selected ? TFT_BLACK : TFT_WHITE, selected ? TFT_GREEN : TFT_DARKGREY);
    display.setCursor(13, y + 3); display.print(frenchUi ? kMenuItemsFr[row] : kMenuItemsEn[row]);
  }
  display.setTextColor(TFT_DARKGREY, TFT_BLACK); display.setCursor(6, 123); display.print(uiText("UP/DOWN MOVE      ENTER OPEN", "HAUT/BAS BOUGER   ENTER OUVRIR"));
}

const char *kEmojiRecipes[] = {":)  HAPPY", ":(  SAD", ";)  WINK", ":D  LAUGH", "<3  LOVE", ":P  PLAYFUL", ":O  SURPRISED", ":/  UNSURE"};
constexpr int kEmojiRecipeCount = sizeof(kEmojiRecipes) / sizeof(kEmojiRecipes[0]);
void drawEmojiRecipes() {
  auto &display=uiCanvas; display.fillScreen(TFT_BLACK); drawHeader(uiText("EMOJI", "EMOJIS")); display.setTextSize(1);
  const int start=std::max(0,emojiRecipeSelection-5);
  for(int i=start;i<kEmojiRecipeCount && i<start+6;i++){const int y=22+(i-start)*15; const bool selected=i==emojiRecipeSelection; display.fillRoundRect(8,y,224,13,3,selected?TFT_DARKGREEN:TFT_BLACK); display.setTextColor(selected?TFT_YELLOW:TFT_WHITE,selected?TFT_DARKGREEN:TFT_BLACK); display.setCursor(14,y+3); display.print(kEmojiRecipes[i]); drawEmoji(i, 200, y, selected?TFT_DARKGREEN:TFT_BLACK);}
  display.setTextColor(TFT_DARKGREY,TFT_BLACK); display.setCursor(7,121); display.print(uiText("UP/DOWN BROWSE  ENTER BACK","HAUT/BAS VOIR  ENTER RETOUR"));
}

void drawRooms() {
  auto &display = uiCanvas; display.fillScreen(TFT_BLACK); drawHeader(uiText("ROOMS", "SALONS")); display.setTextSize(1);
  const int start = std::max(0, roomSelection - 5);
  ListsLock lists;
  for (int index = start; index < static_cast<int>(rooms.size()) && index < start + 6; index++) {
    const int y = 22 + (index - start) * 15; const bool selected = index == roomSelection;
    display.fillRoundRect(6, y, 228, 13, 3, selected ? TFT_GREEN : TFT_DARKGREY);
    display.setTextColor(selected ? TFT_BLACK : TFT_WHITE, selected ? TFT_GREEN : TFT_DARKGREY); display.setCursor(12, y + 3);
    display.print(rooms[index].name.substring(0, 34));
  }
  display.setTextColor(TFT_DARKGREY, TFT_BLACK); display.setCursor(6, 123); display.print(uiText("UP/DOWN CHOOSE    ENTER OPEN", "HAUT/BAS CHOISIR  ENTER OUVRIR"));
}

void drawWalkie() {
  auto &display = uiCanvas; display.fillScreen(TFT_BLACK);
  const bool liveMode = screenMode == ScreenMode::Walkie;
  drawHeader(liveMode ? "WALKIE" : uiText("VOICE MESSAGES", "MESSAGES VOCAUX"));
  if (voiceRecording) {
    display.setTextSize(2); display.setTextColor(TFT_RED, TFT_BLACK); display.setCursor(12, 32);
    display.print(liveMode ? uiText("TRANSMITTING", "TRANSMISSION") : uiText("RECORDING", "ENREGISTRE"));
    display.setTextSize(1); display.setTextColor(TFT_WHITE, TFT_BLACK); display.setCursor(12, 62);
    display.printf("%u.%us / 30s", voiceCapturedTotal / kVoiceSampleRate,
                   (voiceCapturedTotal % kVoiceSampleRate) * 10 / kVoiceSampleRate);
  } else if (liveMode) {
    display.setTextSize(2); display.setTextColor(TFT_GREEN, TFT_BLACK); display.setCursor(31, 39);
    display.print(uiText("READY TO TALK", "PRET A PARLER"));
    display.setTextSize(1); display.setTextColor(TFT_YELLOW, TFT_BLACK); display.setCursor(7, 78);
    display.print(walkieStatus.substring(0, 35));
  } else {
    const auto inbox = voiceInbox();
    if (inbox.empty()) { display.setTextColor(TFT_DARKGREY, TFT_BLACK); display.setCursor(12, 42); display.print(uiText("No voice messages yet", "Aucun message vocal")); }
    else {
      voiceInboxSelection = std::min(voiceInboxSelection, static_cast<int>(inbox.size()) - 1);
      const int first = std::max(0, voiceInboxSelection - 3);
      for (int row = 0; row < 4 && first + row < static_cast<int>(inbox.size()); row++) {
        const int index = first + row; const bool selected = index == voiceInboxSelection; const int y = 23 + row * 17;
        display.fillRoundRect(5, y, 230, 15, 3, selected ? TFT_GREEN : TFT_DARKGREY);
        display.setTextColor(selected ? TFT_BLACK : participantColour(inbox[index].authorId, inbox[index].authorName), selected ? TFT_GREEN : TFT_DARKGREY);
        display.setCursor(9, y + 4); display.printf(frenchUi ? "%-5s  vocal #%lld" : "%-5s  voice #%lld", inbox[index].authorName.substring(0, 5).c_str(), inbox[index].id);
      }
    }
    display.setTextColor(TFT_YELLOW, TFT_BLACK); display.setCursor(7, 94); display.print(walkieStatus.substring(0, 35));
  }
  display.setTextSize(1); display.setTextColor(TFT_DARKGREY, TFT_BLACK);
  if (!liveMode) {
    display.setCursor(6, 111); display.print(uiText("UP/DOWN CHOOSE  ENTER PLAY/STOP", "HAUT/BAS CHOISIR ENTER ECOUTER"));
    display.setCursor(6, 123); display.print(uiText("HOLD SPACE RECORD   MENU BACK", "TENIR ESPACE ENREG. MENU RETOUR"));
  } else {
    display.setCursor(6, 111); display.print(uiText("HOLD SPACE: PUSH TO TALK", "TENIR ESPACE: PARLER"));
    display.setCursor(6, 123); display.print(uiText("RELEASE: STOP       MENU BACK", "RELACHER: FIN       MENU RETOUR"));
  }
}

// BRIGHTNESS (v0.68, Albie): five levels by hand, Left and Right, shown at once.
void drawBrightness() {
  auto &display = uiCanvas; display.fillScreen(TFT_BLACK); drawHeader(uiText("BRIGHTNESS", "LUMINOSITE"));
  display.setTextSize(2); display.setTextColor(TFT_YELLOW, TFT_BLACK);
  const String value = String(brightnessLevel + 1) + "/" + String(kBrightnessLevels);
  display.setCursor(120 - static_cast<int>(value.length()) * 6, 36); display.print(value);
  for (int index = 0; index < kBrightnessLevels; index++)
    display.fillRoundRect(20 + index * 42, 66, 30, 20, 4, index <= brightnessLevel ? TFT_YELLOW : TFT_DARKGREY);
  display.setTextSize(1); display.setTextColor(TFT_DARKGREY, TFT_BLACK);
  display.setCursor(6, 111); display.print(uiText("LEFT/RIGHT CHANGE", "GAUCHE/DROITE REGLER"));
  display.setCursor(6, 123); display.print(uiText("OK BACK", "OK RETOUR"));
}

void drawPlaceNotice(int y) {
  if (placeNotice.isEmpty()) return;
  auto &display = uiCanvas;
  display.setTextSize(1); display.setTextColor(placeNoticeGood ? TFT_GREEN : TFT_RED, TFT_BLACK);
  display.setCursor(6, y); printFont0Text(utf8Head(placeNotice, 38));
}

// PLACES (v0.68): where the device is, and the two ways to teach it a place.
void drawPlaces() {
  auto &display = uiCanvas; display.fillScreen(TFT_BLACK); drawHeader(uiText("PLACES", "LIEUX"));
  display.setTextSize(1); display.setTextColor(TFT_DARKGREY, TFT_BLACK); display.setCursor(8, 25); display.print(uiText("HERE", "ICI"));
  display.setTextSize(2); display.setCursor(8, 35);
  if (herePlace >= 0) { display.setTextColor(TFT_YELLOW, TFT_BLACK); printFont0Text(utf8Head(placeText(herePlace, hereSub), 19)); }
  else {
    display.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
    display.print(!placesSaved ? uiText("NO PLACES YET", "AUCUN LIEU") : !placeJudged ? uiText("LOOKING...", "RECHERCHE...") : uiText("NOT A SAVED PLACE", "LIEU INCONNU"));
  }
  const char *rows[] = {uiText("SAVE THIS PLACE", "ENREGISTRER ICI"), uiText("ADD TO A PLACE", "AJOUTER A UN LIEU")};
  for (int row = 0; row < 2; row++) {
    const int y = 58 + row * 24;
    const bool chosen = row == placesRow;
    display.fillRoundRect(4, y, 232, 22, 4, chosen ? TFT_DARKGREEN : TFT_BLACK);
    if (chosen) display.drawRoundRect(4, y, 232, 22, 4, TFT_YELLOW);
    display.setTextSize(2); display.setTextColor(chosen ? TFT_YELLOW : TFT_WHITE, chosen ? TFT_DARKGREEN : TFT_BLACK);
    display.setCursor(10, y + 4); display.print(rows[row]);
  }
  drawPlaceNotice(109);
  display.setTextSize(1); display.setTextColor(TFT_DARKGREY, TFT_BLACK);
  display.setCursor(6, 123); display.print(uiText("UP/DOWN  ENTER OK  MENU BACK", "HAUT/BAS  ENTER OK  MENU RETOUR"));
}

// ADD TO A PLACE: the saved places, their parts indented under them. Enter on a place names a new part
// of it; DEL deletes the row chosen (a place with its parts), after Enter confirms.
int placePickCount() { int n = 0; for (int i = 0; i < places::kMaxPlaces; i++) if (placeList[i].used() && placeList[i].parent < 0) { n++; for (int c = 0; c < places::kMaxPlaces; c++) if (placeList[c].used() && placeList[c].parent == i) n++; } return n; }
int placePickSlot(int row) {
  int n = 0;
  for (int i = 0; i < places::kMaxPlaces; i++) {
    if (!placeList[i].used() || placeList[i].parent >= 0) continue;
    if (n++ == row) return i;
    for (int c = 0; c < places::kMaxPlaces; c++) if (placeList[c].used() && placeList[c].parent == i && n++ == row) return c;
  }
  return -1;
}

void drawPlacePick() {
  auto &display = uiCanvas; display.fillScreen(TFT_BLACK); drawHeader(uiText("ADD TO", "AJOUTER A"));  // the header's network word starts at x=106
  const int count = placePickCount();
  if (!count) {
    display.setTextSize(2); display.setTextColor(TFT_LIGHTGREY, TFT_BLACK); display.setCursor(8, 40); display.print(uiText("NO PLACES YET", "AUCUN LIEU"));
  }
  placePickRow = std::max(0, std::min(placePickRow, count - 1));
  const int first = std::max(0, std::min(placePickRow - 1, count - 4));
  for (int row = first; row < count && row < first + 4; row++) {
    const int slot = placePickSlot(row), y = 23 + (row - first) * 21;
    const bool chosen = row == placePickRow, sub = placeList[slot].parent >= 0;
    const uint16_t back = chosen ? (placeDeleteAsked ? TFT_RED : TFT_DARKGREEN) : TFT_BLACK;
    display.fillRoundRect(4, y, 232, 20, 4, back);
    display.setTextSize(2); display.setTextColor(chosen ? TFT_YELLOW : sub ? TFT_LIGHTGREY : TFT_WHITE, back);
    display.setCursor(sub ? 34 : 10, y + 3); printFont0Text(utf8Head(placeList[slot].name, sub ? 16 : 18));
  }
  display.setTextSize(1);
  if (placeDeleteAsked && count) {
    display.setTextColor(TFT_RED, TFT_BLACK); display.setCursor(6, 110);
    display.print(uiText("DELETE IT? ENTER YES, OTHER KEY NO", "EFFACER? ENTER OUI, AUTRE TOUCHE NON"));
  } else drawPlaceNotice(110);
  display.setTextSize(1); display.setTextColor(TFT_DARKGREY, TFT_BLACK); display.setCursor(6, 123);
  display.print(uiText("ENTER CHOOSE  DEL DELETE  MENU BACK", "ENTER CHOISIR DEL EFFACER MENU RETOUR"));
}

// The name of a new place, or of a new part of one. The scan asked for on the way here fills the print.
void drawPlaceName() {
  auto &display = uiCanvas; display.fillScreen(TFT_BLACK);
  if (placeParent < 0) drawHeader(uiText("NEW PLACE", "NOUVEAU LIEU"));
  else drawHeader(uiText("NEW PART", "PARTIE"));
  display.setTextSize(1); display.setTextColor(TFT_DARKGREY, TFT_BLACK); display.setCursor(8, 26);
  if (placeParent >= 0) { display.print(uiText("PART OF ", "DANS ")); printFont0Text(utf8Head(placeList[placeParent].name, 28)); }
  else display.print(uiText("NAME OF THIS PLACE", "NOM DE CE LIEU"));
  display.fillRoundRect(4, 40, 232, 26, 4, TFT_DARKGREY);
  display.setTextSize(2); display.setTextColor(TFT_WHITE, TFT_DARKGREY); display.setCursor(10, 46);
  printFont0Text(placeName); display.print("_");
  display.setTextSize(1); display.setCursor(8, 76);
  const bool scanned = placeScanSeq != placeScanAskedSeq;
  if (!scanned) { display.setTextColor(TFT_LIGHTGREY, TFT_BLACK); display.print(uiText("LOOKING AT THE WI-FI AROUND...", "JE REGARDE LE WI-FI AUTOUR...")); }
  else if (!placeScan.count) { display.setTextColor(TFT_RED, TFT_BLACK); display.print(uiText("NO WI-FI HERE: CAN'T SAVE", "PAS DE WI-FI ICI: IMPOSSIBLE")); }
  else { display.setTextColor(TFT_GREEN, TFT_BLACK); display.printf(frenchUi ? (placeScanNetworks == 1 ? "%d RESEAU AUTOUR" : "%d RESEAUX AUTOUR") : (placeScanNetworks == 1 ? "%d NETWORK AROUND" : "%d NETWORKS AROUND"), placeScanNetworks); }
  drawPlaceNotice(96);
  display.setTextSize(1); display.setTextColor(TFT_DARKGREY, TFT_BLACK); display.setCursor(6, 123);
  display.print(uiText("TYPE  ENTER SAVE  MENU CANCEL", "TAPER ENTER GARDER MENU ANNULER"));
}

// ---- PLACES: saving ----
void askPlaceScan() { placeScanAskedSeq = placeScanSeq; placeScanAskedAt = millis(); placeScanWanted = true; }
void setPlaceNotice(const String &text, bool good) { placeNotice = text; placeNoticeGood = good; }

void savePlaceNow() {
  placeSaveWaiting = false;
  places::Print scan;
  xSemaphoreTake(stateMutex, portMAX_DELAY); scan = placeScan; xSemaphoreGive(stateMutex);
  if (!scan.count) { setPlaceNotice(uiText("NO WI-FI HERE: NOT SAVED", "PAS DE WI-FI ICI: PAS GARDE"), false); return; }
  const int slot = places::freeSlot(placeList);
  if (slot < 0) { setPlaceNotice(uiText("12 PLACES ALREADY: DELETE ONE", "DEJA 12 LIEUX: EFFACES-EN UN"), false); return; }
  String name = placeName; name.trim();
  places::Place place;
  strncpy(place.name, name.c_str(), places::kNameBytes - 1);
  place.parent = static_cast<int8_t>(placeParent); place.prints = 1;
  placeList[slot] = place;
  writePlacePrint(slot, 0, scan);
  savePlaceList();
  if (placeParent >= 0) { herePlace = placeParent; hereSub = slot; } else { herePlace = slot; hereSub = -1; }
  placeJudged = true;
  Serial.printf("PLACES saved %s (%u access points)\n", placeText(herePlace, hereSub).c_str(), scan.count);
  setPlaceNotice(String(uiText("SAVED: ", "GARDE: ")) + placeText(herePlace, hereSub), true);
  placesRow = 0; screenMode = ScreenMode::Places; renderDirty = true;
}

// Loop: a save waiting for its scan, and a scan that never came.
void servicePlaceSave() {
  if (screenMode != ScreenMode::PlaceName) return;
  const bool scanned = placeScanSeq != placeScanAskedSeq;
  if (placeSaveWaiting && scanned) { savePlaceNow(); return; }
  if (!scanned && millis() - placeScanAskedAt > 20000) {
    placeSaveWaiting = false; placeScanAskedAt = millis();
    setPlaceNotice(localOnlyMode ? uiText("LOCAL MODE: NO WI-FI SCAN", "MODE LOCAL: PAS DE WI-FI") : uiText("WI-FI SCAN FAILED: TRYING AGAIN", "SCAN WI-FI RATE: J'ESSAIE ENCORE"), false);
    if (!localOnlyMode) placeScanWanted = true;
    renderDirty = true;
  }
}

String volumeValueText(int row) {
  if (row == 2) return mediaLevel == 0 ? String(uiText("MUTE", "MUET")) : String(mediaLevel) + "/" + String(kMediaSteps);
  const uint8_t level = row == 0 ? alarmLevel : systemLevel;
  return frenchUi ? kVolumeNamesFr[level] : kVolumeNames[level];
}

// Three rows, ALARM / SYSTEM / MEDIA: Up and Down choose one, Left and Right change it.
void drawVolume() {
  auto &display = uiCanvas; display.fillScreen(TFT_BLACK); drawHeader("VOLUME");
  const char *labels[] = {uiText("ALARM", "ALARME"), uiText("SYSTEM", "SYSTEME"), uiText("MEDIA", "MEDIAS")};
  for (int row = 0; row < 3; row++) {
    const int y = 25 + row * 28;
    const bool chosen = row == volumeRow;
    if (chosen) display.drawRoundRect(4, y - 3, 232, 26, 4, TFT_YELLOW);
    display.setTextSize(2); display.setTextColor(chosen ? TFT_YELLOW : TFT_WHITE, TFT_BLACK);
    display.setCursor(10, y); display.print(labels[row]);
    const String value = volumeValueText(row);
    display.setCursor(230 - static_cast<int>(value.length()) * 12, y); display.print(value);
    const int segments = row == 2 ? kMediaSteps : 4;
    const int level = row == 0 ? alarmLevel : row == 1 ? systemLevel : mediaLevel;
    const int slot = 220 / segments;
    for (int index = 0; index < segments; index++)
      display.fillRect(10 + index * slot, y + 16, slot - 2, 4, index < level ? (chosen ? TFT_GREEN : TFT_DARKGREEN) : TFT_DARKGREY);
  }
  display.setTextSize(1); display.setTextColor(TFT_DARKGREY, TFT_BLACK);
  display.setCursor(6, 111); display.print(uiText("UP/DOWN CHOOSE  LEFT/RIGHT CHANGE", "HAUT/BAS CHOISIR GAUCHE/DROITE REGLER"));
  display.setCursor(6, 123); display.print(uiText("OK BACK", "OK RETOUR"));
}

String utf8Head(const String &text, size_t maximumCharacters);
void drawStatus() {
  auto &display = uiCanvas; display.fillScreen(TFT_BLACK); drawHeader(uiText("STATUS", "ETAT")); display.setTextSize(1);
  display.setTextColor(TFT_YELLOW, TFT_DARKGREEN); display.setCursor(78, 6); display.printf("%d/3", statusPage + 1);
  display.setTextColor(TFT_WHITE, TFT_BLACK); display.setCursor(6, 29);
  if (statusPage == 0) {
    // The link: which way messages go, and the exact step that failed, large enough to read out.
    const LinkMode mode = linkMode();
    display.setTextSize(2); display.setCursor(6, 25);
    display.setTextColor(mode == LinkMode::Online ? TFT_GREEN : mode == LinkMode::Nearby ? TFT_YELLOW : TFT_ORANGE, TFT_BLACK);
    display.print(mode == LinkMode::Online ? uiText("ONLINE", "EN LIGNE") : mode == LinkMode::Nearby ? uiText("NEARBY ONLY", "PROXIMITE SEULE")
                  : mode == LinkMode::Offline ? uiText("OFFLINE", "HORS LIGNE") : uiText("STARTING", "DEMARRAGE"));
    display.setCursor(6, 45); display.setTextColor(serverStage == ServerStage::Ok ? TFT_GREEN : serverStage == ServerStage::Unknown ? TFT_LIGHTGREY : TFT_RED, TFT_BLACK);
    display.print(serverStageText());
    display.setTextSize(1); display.setTextColor(TFT_WHITE, TFT_BLACK);
    int y = 66;
    auto line = [&](const String &text) { display.setCursor(6, y); display.print(text.substring(0, 38)); y += 10; };
    if (mode == LinkMode::Nearby) line(uiText("TEXTS REACH NEARBY DEVICES ONLY", "TEXTES: APPAREILS PROCHES SEULEMENT"));
    const String status = networkStatus.get();
    if (WiFi.status() == WL_CONNECTED) line("WI-FI  " + utf8Head(currentSsid.get(), 18) + " " + String(wifiRssi) + " dBm");
    else line(String("WI-FI  ") + (status == "ESPNOW ONLY" ? uiText("no saved network here", "aucun reseau connu ici")
                                  : status == "JOIN FAILED" ? uiText("join failed (password?)", "echec (mot de passe?)") : status.c_str()));
    { char sync[40]; library::cardSyncText(sync, sizeof sync); line(String(uiText("MUSIC  ", "MUSIQUE  ")) + sync); }
    const String detail = serverStageDetail.get();
    if (serverStage == ServerStage::Auth || serverStage == ServerStage::Http) line(String("HTTP ") + serverStageStatus + "  " + detail);
    else if (detail.length()) line(detail);
    const uint32_t age = serverStageAt ? (millis() - serverStageAt) / 1000 : 0;
    line(String(uiText("TRIED ", "ESSAI ")) + (serverStageAt ? String(age) + "s" : String("-")) + uiText("  CLOCK ", "  HEURE ") +
         (clockFromNtp ? uiText("set", "ok") : uiText("not set", "inconnue")));
    size_t waiting = 0, failed = 0;
    xSemaphoreTake(stateMutex, portMAX_DELAY);
    for (const auto &entry : outboxEntries) (entry.state == outbox::State::Failed ? failed : waiting)++;
    xSemaphoreGive(stateMutex);
    if (y <= 106) line(String(uiText("OUTBOX ", "ENVOI ")) + waiting + uiText(" waiting, ", " en attente, ") + failed + uiText(" failed", " refuses"));
  } else if (statusPage == 1) {
    display.printf(frenchUi ? "APPAREIL  %s\n" : "NODE      %s\n", kDeviceName);
    display.printf("WIFI      %s\n", currentSsid.isEmpty() ? "offline" : currentSsid.get().c_str());
    display.printf(frenchUi ? "ETAT      %s\n" : "STATE     %s\n", networkStatus.get().c_str()); display.printf(frenchUi ? "HEURE     %s\n" : "TIME      %s\n", clockTier() == clocktrust::Tier::Synced ? uiText("synced", "a jour") : clockTier() == clocktrust::Tier::Estimated ? uiText("estimated", "estimee") : uiText("unknown", "inconnue"));
    // What the last time server answer corrected: negative means the chip ran fast (v0.67).
    if (lastDriftKnown) display.printf(frenchUi ? "DERIVE    %+.0fs %.1fh, %.1fh dodo\n" : "DRIFT     %+.0fs %.1fh, %.1fh asleep\n", lastDriftS, lastDriftOverH, lastDriftAsleepH);
    else display.printf(frenchUi ? "DERIVE    -\n" : "DRIFT     -\n");
    display.printf(frenchUi ? "BATTERIE  %d%%  %d mV\n" : "BATTERY   %d%%  %d mV\n", batteryLevel, batteryVoltageMv);
    display.printf(frenchUi ? "ALIM.     %s\n" : "POWER     %s\n", externalPowerDetected ? uiText("cable detected", "cable detecte") : uiText("not detected", "non detecte"));
    display.printf("SD/KEY    %s / %s\n", sdReady ? "ready" : "missing", keyboardReady ? "ready" : "fault");
    display.printf("HTTP/HEAP %d / %u\n", lastHttpStatus, ESP.getFreeHeap());
  } else {
    const bool hasError = lastSyncError != "NONE";
    const uint32_t errorAgeSeconds = hasError ? (millis() - lastSyncErrorAt) / 1000 : 0;
    display.printf("ERROR     %s\n", lastSyncError.substring(0, 25).c_str());
    display.printf("DETAIL    %s\n", hasError ? lastSyncDetail.substring(0, 25).c_str() : "no sync failures");
    display.printf("HTTP/BYTES %d / %u\n", lastSyncErrorHttpStatus, lastSyncResponseBytes);
    display.printf("HEAP      %u\n", lastSyncErrorHeap);
    display.printf("ROOM      %s\n", hasError ? lastSyncErrorRoom.substring(0, 25).c_str() : "-");
    display.printf("PHASE     %s\n", hasError ? (lastSyncErrorInitial ? "INITIAL" : "LIVE") : "-");
    display.printf("AGE       %us\n", errorAgeSeconds);
  }
  display.setTextColor(TFT_DARKGREY, TFT_BLACK); display.setCursor(6, 123); display.print(uiText("LEFT/RIGHT PAGE  OK BACK", "GAUCHE/DROITE PAGE OK RETOUR"));
}

void drawNetworks() {
  auto &display = uiCanvas; display.fillScreen(TFT_BLACK); drawHeader(uiText("NETWORKS", "RESEAUX")); display.setTextSize(1);
  if (scannedNetworks.empty()) {
    display.setTextColor(TFT_WHITE, TFT_BLACK); display.setCursor(6, 38); display.print(uiText("No networks found", "Aucun reseau trouve"));
  } else {
    const int first = std::max(0, networkSelection - 3);
    for (int row = 0; row < 6 && first + row < static_cast<int>(scannedNetworks.size()); row++) {
      const int index = first + row; const auto &network = scannedNetworks[index]; const int y = 23 + row * 16;
      const bool selected = index == networkSelection;
      display.fillRect(3, y, 234, 14, selected ? TFT_GREEN : TFT_BLACK);
      display.setTextColor(selected ? TFT_BLACK : TFT_WHITE, selected ? TFT_GREEN : TFT_BLACK);
      display.setCursor(6, y + 3); display.printf("%c %-22s %3d", network.open ? ' ' : '*', network.ssid.substring(0, 22).c_str(), network.rssi);
    }
  }
  display.setTextColor(TFT_DARKGREY, TFT_BLACK); display.setCursor(6, 121); display.print(uiText("ARROWS  OK JOIN  LEFT BACK", "FLECHES OK JOINDRE GAUCHE RETOUR"));
}

void drawNetworkPassword() {
  auto &display = uiCanvas; display.fillScreen(TFT_BLACK); drawHeader(uiText("JOIN WIFI", "JOINDRE WIFI")); display.setTextSize(1);
  display.setTextColor(TFT_YELLOW, TFT_BLACK); display.setCursor(6, 28); display.print(selectedSsid.substring(0, 28));
  display.setTextColor(TFT_WHITE, TFT_BLACK); display.setCursor(6, 52); display.print(uiText("PASSWORD", "MOT DE PASSE"));
  display.fillRoundRect(5, 65, 230, 24, 4, TFT_DARKGREY);
  display.setTextColor(TFT_WHITE, TFT_DARKGREY); display.setCursor(10, 73);
  display.print(networkPassword.substring(networkPassword.length() > 28 ? networkPassword.length() - 28 : 0));
  display.setTextColor(TFT_DARKGREY, TFT_BLACK); display.setCursor(6, 104); display.print(networkStatus.substring(0, 34));
  display.setCursor(6, 121); display.print(uiText("TYPE  ENTER JOIN  MENU CANCEL", "TAPER ENTER JOINDRE MENU ANNULER"));
}

void drawChargingConfirm() {
  auto &display = uiCanvas; display.fillScreen(TFT_BLACK); drawHeader(uiText("CHARGE MODE", "MODE CHARGE"));
  display.setTextSize(2); display.setTextColor(TFT_YELLOW, TFT_BLACK); display.setCursor(45, 30);
  display.print(uiText("CHARGING", "CHARGE"));
  display.setTextSize(1); display.setTextColor(TFT_WHITE, TFT_BLACK); display.setCursor(24, 64);
  display.print(uiText("PAUSES CHAT + RADIO", "PAUSE CHAT + RADIO"));
  display.setTextColor(TFT_DARKGREY, TFT_BLACK); display.setCursor(6, 110);
  display.print(uiText("LOW-POWER BATTERY HISTORY", "HISTORIQUE BATTERIE"));
  display.setCursor(6, 123); display.print(uiText("LEFT CANCEL       ENTER START", "GAUCHE ANNULER    ENTER DEMARRER"));
}

int chargePlotY(int millivolts) {
  const int clamped = std::max(kChargePlotMinMv, std::min(kChargePlotMaxMv, millivolts));
  return 109 - (clamped - kChargePlotMinMv) * 34 / (kChargePlotMaxMv - kChargePlotMinMv);
}

void drawCharging() {
  auto &display = uiCanvas; display.fillScreen(TFT_BLACK); drawHeader(uiText("CHARGING", "CHARGE"));
  const int filteredMv = static_cast<int>(batteryFilteredMv + 0.5f);
  const uint32_t elapsedMinutes = (millis() - chargeSessionStartedAt) / 60000;
  display.setTextSize(3); display.setTextColor(TFT_YELLOW, TFT_BLACK); display.setCursor(7, 27);
  display.printf("%d%%", batteryLevel);
  display.setTextSize(2); display.setTextColor(TFT_WHITE, TFT_BLACK); display.setCursor(132, 29);
  display.printf("%d mV", filteredMv);
  display.setTextSize(1); display.setTextColor(TFT_LIGHTGREY, TFT_BLACK); display.setCursor(150, 53);
  display.printf("%02lu:%02lu elapsed", static_cast<unsigned long>(elapsedMinutes / 60), static_cast<unsigned long>(elapsedMinutes % 60));

  constexpr int plotLeft = 8, plotRight = 232, plotBottom = 110;
  display.drawFastHLine(plotLeft, plotBottom, plotRight - plotLeft + 1, TFT_DARKGREY);
  if (chargePlotCount == 1) {
    display.fillCircle(plotLeft, chargePlotY(chargePlot[0].filteredMv), 2, TFT_GREEN);
  } else if (chargePlotCount > 1) {
    for (size_t index = 1; index < chargePlotCount; index++) {
      const int x0 = plotLeft + static_cast<int>((index - 1) * (plotRight - plotLeft) / (chargePlotCount - 1));
      const int x1 = plotLeft + static_cast<int>(index * (plotRight - plotLeft) / (chargePlotCount - 1));
      display.drawLine(x0, chargePlotY(chargePlot[index - 1].filteredMv), x1, chargePlotY(chargePlot[index].filteredMv), TFT_GREEN);
    }
  }
  display.setTextColor(TFT_DARKGREY, TFT_BLACK); display.setCursor(5, 123);
  display.print(uiText("LEFT EXIT   ENTER SCREEN OFF", "GAUCHE SORTIR  ENTER ECRAN OFF"));
}

void drawFoxFinding() {
  auto &display = uiCanvas; display.fillScreen(TFT_BLACK); drawHeader(uiText("FOX FINDING", "CHASSE RENARD"));
  display.setTextSize(1);
  if (foxState == FoxState::Idle || foxState == FoxState::Selecting) {
    display.setTextColor(TFT_LIGHTGREY, TFT_BLACK); display.setCursor(6, 24);
    display.print(uiText("NEARBY PARTICIPANTS", "PARTICIPANTS PROCHES"));
    const bool packInvite = foxPackInviteSession && millis() - foxPackInviteAt <= supachat::fox::kPeerFreshMs;
    if (packInvite) { display.setTextColor(TFT_CYAN, TFT_BLACK); display.setCursor(6, 34); display.printf("JOIN PACK: %s + %s", foxPackInviteHunterName, foxPackInviteQuarryName); }
    if (!foxPeerCount) { display.setTextColor(TFT_YELLOW, TFT_BLACK); display.setCursor(30, 58); display.print(uiText("Waiting for beacons...", "Attente des balises...")); }
    for (size_t index = 0; index < foxPeerCount && index < 5; ++index) {
      const int y = (packInvite ? 52 : 39) + static_cast<int>(index) * 14; const bool selected = !packInvite && static_cast<int>(index) == foxPeerSelection;
      display.fillRoundRect(6, y, 228, 12, 3, selected ? TFT_GREEN : TFT_DARKGREY);
      display.setTextColor(selected ? TFT_BLACK : TFT_WHITE, selected ? TFT_GREEN : TFT_DARKGREY); display.setCursor(12, y + 3);
      display.printf("%-12s %4d dBm", foxPeers[index].name, foxPeers[index].rssi);
    }
    display.setTextColor(TFT_DARKGREY, TFT_BLACK); display.setCursor(6, 123); display.print(packInvite ? uiText("LEFT BACK          ENTER JOIN", "GAUCHE RETOUR   ENTER REJOINDRE") : uiText("LEFT BACK        ENTER REQUEST", "GAUCHE RETOUR   ENTER DEMANDE")); return;
  }
  display.setTextColor(TFT_WHITE, TFT_BLACK); display.setCursor(6, 25); display.printf("%s  %d dBm", foxTargetName, foxRssiTrend.average());
  const char *phase = foxState == FoxState::Requesting ? "REQUESTING" : foxState == FoxState::Acquiring ? "SCANNING PLACE" : foxState == FoxState::TargetActive ? "HELPING SEEKER" : foxState == FoxState::SignalLost ? "SIGNAL LOST" : foxRssiTrend.guidance();
  const uint32_t phaseColour = foxState == FoxState::SignalLost ? TFT_RED : strcmp(phase, "WARMER") == 0 ? TFT_GREEN : strcmp(phase, "COLDER") == 0 ? TFT_ORANGE : TFT_YELLOW;
  display.setTextSize(2); display.setTextColor(phaseColour, TFT_BLACK); display.setCursor(18, 48); display.print(phase);
  display.setTextSize(1); display.setTextColor(TFT_LIGHTGREY, TFT_BLACK); display.setCursor(6, 80);
  if (foxPlaceMatch.confidence) display.printf("PLACE %u%%  %u MATCHES  CONF %u", foxPlaceMatch.similarity, foxPlaceMatch.overlap, foxPlaceMatch.confidence);
  else display.print(uiText("PLACEPRINT NOT READY", "EMPREINTE EN ATTENTE"));
  size_t freshPack = 0; for (size_t index = 0; index < foxPackEvidenceCount; ++index) if (millis() - foxPackEvidence[index].receivedAt <= supachat::fox::kPackFreshMs) ++freshPack;
  const int best = supachat::fox::bestEvidence(foxPackEvidence.data(), foxPackEvidenceCount, millis());
  display.setCursor(6, 96);
  if (freshPack > 1 && best >= 0) { FoxPeer *leader = findFoxPeerById(foxPackEvidence[best].hunterId); display.printf("PACK %u  LEAD %s", static_cast<unsigned>(freshPack), leader ? leader->name : foxPackEvidence[best].hunterId); }
  else display.print(uiText("SOLO - NOTES SHARED", "SOLO - NOTES PARTAGEES"));
  display.setTextColor(TFT_DARKGREY, TFT_BLACK); display.setCursor(6, 123); display.print(uiText("LEFT END        NO METRES/GPS", "GAUCHE FIN     SANS METRES/GPS"));
}

// HOME and its apps. SUPACHAT is the existing chat; the others live below.
enum class AppId : uint8_t { Chat, Music, Books, Remote, Timer, Alarm, Clock, ScreenTime, Stopwatch, Wifi, Volume, Status, Language, Charging, Local, Changelog, System, Agenda, Brightness, Places };
struct HomeApp { AppId id; const char *english; const char *french; };
// Pages of four, in order. A label fits a tile at 9 characters: see design-reference-cardputer.
constexpr HomeApp kHomeApps[] = {{AppId::Chat, "SUPACHAT", "SUPACHAT"}, {AppId::Music, "MUSIC", "MUSIQUE"}, {AppId::Books, "BOOKS", "LIVRES"}, {AppId::Remote, "R/C", "R/C"},
                                 {AppId::Timer, "TIMER", "MINUTEUR"}, {AppId::Alarm, "ALARM", "REVEIL"}, {AppId::Clock, "CLOCK", "HORLOGE"}, {AppId::Stopwatch, "STOPWATCH", "CHRONO"},
                                 {AppId::Wifi, "WI-FI", "WI-FI"}, {AppId::Volume, "VOLUME", "VOLUME"}, {AppId::Status, "STATUS", "ETAT"}, {AppId::Language, "LANGUAGE", "LANGUE"},
                                 {AppId::Charging, "CHARGING", "CHARGE"}, {AppId::Local, "LOCAL OFF", "LOCAL NON"}, {AppId::Changelog, "CHANGELOG", "VERSIONS"}, {AppId::System, "SYSTEM", "SYSTEME"},
                                 // Screen time made room for CLOCK beside TIMER and ALARM (Albie, 2026-11-22); the other tiles kept their places.
                                 {AppId::ScreenTime, "SCREEN", "ECRAN"},
                                 // The morning's agenda, to re-read after the alarm (v0.66): on the short page, so no tile moves.
                                 {AppId::Agenda, "AGENDA", "AGENDA"},
                                 // Brightness (Albie) and places (v0.68) fill the short page: no tile moves. BRIGHTNESS is 10
                                 // letters, one past a tile, so the tile says BRIGHT and the screen's header says it in full.
                                 {AppId::Brightness, "BRIGHT", "LUMIERE"}, {AppId::Places, "PLACES", "LIEUX"}};
constexpr int kHomeAppCount = sizeof(kHomeApps) / sizeof(kHomeApps[0]);
constexpr int kHomeAppsPerPage = 4;
// The last page may be short: its empty tiles aren't drawn, and a move onto one bumps.
constexpr int kHomePageCount = (kHomeAppCount + kHomeAppsPerPage - 1) / kHomeAppsPerPage;
int homeSelection = 0;
// The bump at the end of the pages: the grid knocks against the edge it can't pass, then settles.
constexpr uint32_t kHomeBumpMs = 240;
uint32_t homeBumpAt = 0;
int homeBumpDirection = 0;
String homeNotice;

// MUSIC opens on two choices of mood, PLAY LIKED and SURPRISE ME (Jay, 2026-12-24); the lists and the search
// are one level down, under MORE (MusicMore).
enum class LibraryView : uint8_t { MusicRoot, MusicMore, CardAlbums, Albums, Tracks, Liked, SearchResults };
// Where the songs playing came from: a list under MORE, the kid's liked songs, or Surprise me. Liked and
// Surprise ask the library for their songs; a voice request or a recommender can become one more source.
enum class PlaySource : uint8_t { List, Liked, Surprise };
PlaySource playSource = PlaySource::List;
PlaySource vibeWanted = PlaySource::List;  // Liked or Surprise chosen, its songs on their way
bool vibeRefill = false;                   // the batch playing ran out: the next one is on its way
bool vibeFromCard = false;                 // Play liked with no server: the owner's songs on the card
String vibeNotice;                         // why a choice didn't start, on the MUSIC screen
String tasteLogPending;                    // likes and skips waiting for the card (serviceTasteLog)
constexpr int kVibeChoices = 3;            // PLAY LIKED, SURPRISE ME, MORE
library::Collection libraryCollection = library::Collection::Music;
LibraryView libraryView = LibraryView::MusicRoot;
std::vector<library::Item> libraryItems;
std::vector<library::Item> playQueue;
library::Collection queueCollection = library::Collection::Music;
String libraryTitle;
String libraryAlbumTitle;
String librarySearchText;
int librarySelection = 0;
int libraryOffset = 0;
int queueIndex = -1;
uint32_t lastBookmarkAt = 0;
uint32_t lastMediaRenderAt = 0;
bool tracksFromCardList = false;
String libraryFolder;
String queueFolder;
volatile bool mediaStarting = false;
os::Owner playingOwner = os::Owner::Music;
bool adjacentWanted = false;
bool mediaTasksWanted = false;
bool queueEnded = false;
uint32_t homeNoticeAt = 0;
bool homeNoticeGood = false;  // Good news (new songs) in green; faults and refusals stay red.

String utf8Head(const String &text, size_t maximumCharacters) {
  size_t characters = 0;
  for (size_t index = 0; index < text.length(); index++) {
    if ((static_cast<uint8_t>(text[index]) & 0xC0) == 0x80) continue;
    if (characters == maximumCharacters) return text.substring(0, index);
    characters++;
  }
  return text;
}

String clockText(uint32_t seconds) {
  char text[12];
  if (seconds >= 3600) snprintf(text, sizeof(text), "%u:%02u:%02u", static_cast<unsigned>(seconds / 3600), static_cast<unsigned>(seconds / 60 % 60), static_cast<unsigned>(seconds % 60));
  else snprintf(text, sizeof(text), "%u:%02u", static_cast<unsigned>(seconds / 60), static_cast<unsigned>(seconds % 60));
  return text;
}

const library::Item *nowPlayingItem() {
  return queueIndex >= 0 && queueIndex < static_cast<int>(playQueue.size()) ? &playQueue[queueIndex] : nullptr;
}

String clockLine();
void drawHome() {
  auto &display = uiCanvas; display.fillScreen(TFT_BLACK); drawHeader("HOME");
  const int page = homeSelection / kHomeAppsPerPage;
  int bump = 0;
  if (homeBumpAt) {
    const uint32_t elapsed = millis() - homeBumpAt;
    bump = homeBumpDirection * (elapsed < 60 ? 6 : elapsed < 120 ? -3 : elapsed < 180 ? 2 : 0);
    if (homeBumpDirection) display.fillRect(homeBumpDirection < 0 ? 0 : 236, 24, 4, 77, TFT_RED);
  }
  for (int slot = 0; slot < kHomeAppsPerPage; slot++) {
    const int index = page * kHomeAppsPerPage + slot;
    if (index >= kHomeAppCount) break;
    const int x = 6 + (slot % 2) * 117 + bump; const int y = 24 + (slot / 2) * 41; const bool selected = index == homeSelection;
    display.fillRoundRect(x, y, 111, 36, 4, selected ? TFT_GREEN : TFT_DARKGREY);
    display.setTextSize(2); display.setTextColor(selected ? TFT_BLACK : TFT_WHITE, selected ? TFT_GREEN : TFT_DARKGREY);
    const char *label = frenchUi ? kHomeApps[index].french : kHomeApps[index].english;
    if (kHomeApps[index].id == AppId::Local && localOnlyMode) label = uiText("LOCAL ON", "LOCAL OUI");
    display.setCursor(x + (111 - static_cast<int>(strlen(label)) * 12) / 2, y + 10); display.print(label);
  }
  for (int dot = 0; dot < kHomePageCount; dot++) display.fillCircle(120 + (dot * 2 - kHomePageCount + 1) * 7, 105, 3, dot == page ? TFT_GREEN : TFT_DARKGREY);
  display.setTextSize(1);
  const auto *playing = nowPlayingItem();
  if (homeNotice.length()) { display.setTextColor(homeNoticeGood ? TFT_GREEN : TFT_RED, TFT_BLACK); display.setCursor(6, 112); display.print(homeNotice.substring(0, 38)); }
  else if (clockLine().length()) { display.setTextColor(TFT_CYAN, TFT_BLACK); display.setCursor(6, 112); display.print(clockLine()); }
  else if (playing && media::active()) { display.setTextColor(TFT_YELLOW, TFT_BLACK); display.setCursor(6, 112); printFont0Text(utf8Head(playing->title, 37)); }
  display.setTextColor(TFT_DARKGREY, TFT_BLACK); display.setCursor(6, 123); display.print(uiText("ARROWS MOVE       ENTER OPEN", "FLECHES           ENTER OUVRIR"));
}

// A song list of a music folder on the card (not the alarm picker's): its songs carry checks.
constexpr int kCheckRowChars = 35;  // 37 cells less the check's gutter
uint32_t librarySelectedAt = 0;     // when the selection last moved: the long name's scroll starts there
bool checkableList();
String utf8From(const String &text, int characters) {
  size_t at = 0;
  for (int skipped = 0; skipped < characters && at < text.length(); skipped++) {
    at++;
    while (at < text.length() && (static_cast<uint8_t>(text[at]) & 0xC0) == 0x80) at++;
  }
  return text.substring(at);
}

// MUSIC: two big choices at Font0 x2, as HOME's tiles, and the lists one slim row below (Jay, 2026-12-24:
// "looking at tiny little lines is not a very pleasant thing to do").
void drawMusicVibe() {
  auto &display = uiCanvas; display.fillScreen(TFT_BLACK); drawHeader(uiText("MUSIC", "MUSIQUE"));
  const char *labels[2] = {uiText("PLAY LIKED", "CHANSONS AIMÉES"), uiText("SURPRISE ME", "SURPRENDS-MOI")};
  const bool playing = media::active() && queueCollection == library::Collection::Music;
  for (int choice = 0; choice < 2; choice++) {
    const int y = 23 + choice * 36; const bool selected = librarySelection == choice;
    const uint16_t paper = selected ? TFT_GREEN : TFT_DARKGREY, ink = selected ? TFT_BLACK : TFT_WHITE;
    display.fillRoundRect(3, y, 234, 32, 4, paper);
    display.setTextSize(2); display.setTextColor(ink, paper);
    const String label = labels[choice];
    display.setCursor(120 - static_cast<int>(utf8CharacterCount(label)) * 6, y + 9); printFont0Text(label);
    // The choice playing now has a play mark.
    if (playing && playSource == (choice == 0 ? PlaySource::Liked : PlaySource::Surprise)) display.fillTriangle(10, y + 10, 10, y + 22, 18, y + 16, ink);
  }
  display.setTextSize(1);
  const bool moreSelected = librarySelection == 2;
  display.fillRoundRect(3, 95, 234, 13, 3, moreSelected ? TFT_GREEN : TFT_BLACK);
  display.setTextColor(moreSelected ? TFT_BLACK : TFT_DARKGREY, moreSelected ? TFT_GREEN : TFT_BLACK);
  display.setCursor(7, 98); display.print(uiText("MORE: LISTS AND SEARCH", "PLUS: LISTES ET RECHERCHE"));
  // One line: songs being found, why a choice didn't start, or what is playing.
  display.setCursor(6, 112);
  const auto *item = nowPlayingItem();
  if (vibeWanted != PlaySource::List) { display.setTextColor(TFT_YELLOW, TFT_BLACK); display.print(uiText("FINDING SONGS...", "JE CHERCHE DES CHANSONS...")); }
  else if (vibeNotice.length()) { display.setTextColor(TFT_RED, TFT_BLACK); printFont0Text(utf8Head(vibeNotice, 38)); }
  else if (playing && item) { display.setTextColor(TFT_YELLOW, TFT_BLACK); printFont0Text(utf8Head(item->title, 38)); }
  display.setTextColor(TFT_DARKGREY, TFT_BLACK); display.setCursor(6, 123);
  if (playing) display.print(uiText("ENTER CHOOSE   RIGHT NOW PLAYING", "ENTER CHOISIR  DROITE EN LECTURE"));
  else display.print(uiText("UP/DOWN MOVE   ENTER CHOOSE", "HAUT/BAS BOUGER  ENTER CHOISIR"));
}

void drawLibrary() {
  if (libraryView == LibraryView::MusicRoot) { drawMusicVibe(); return; }
  auto &display = uiCanvas; display.fillScreen(TFT_BLACK); drawHeader(utf8Head(libraryTitle, 16).c_str());
  const auto status = library::status();
  if (status == library::Status::Loading) {
    display.setTextColor(TFT_YELLOW, TFT_BLACK); display.setCursor(12, 50); display.print(uiText("LOADING...", "CHARGEMENT..."));
  } else if (status == library::Status::Failed) {
    display.setTextColor(TFT_RED, TFT_BLACK); display.setCursor(12, 50); display.print(failureText(library::failure()));
  } else if (libraryItems.empty()) {
    display.setTextColor(TFT_DARKGREY, TFT_BLACK); display.setCursor(12, 50); display.print(uiText("NOTHING HERE", "RIEN ICI"));
  }
  // Large type (reading mode): 2x, 4 rows of 17 characters; normally 7 rows of 35-37.
  const int kRows = readingMode ? 4 : 7, rowHeight = readingMode ? 21 : 14;
  const int rowChars = readingMode ? 17 : kCheckRowChars;
  const int first = constrain(librarySelection - kRows / 2, 0, std::max(0, static_cast<int>(libraryItems.size()) - kRows));
  if (status != library::Status::Loading && status != library::Status::Failed) {
    for (int row = 0; row < kRows && first + row < static_cast<int>(libraryItems.size()); row++) {
      const auto &item = libraryItems[first + row]; const int y = 22 + row * rowHeight; const bool selected = first + row == librarySelection;
      display.fillRoundRect(3, y, 234, rowHeight - 1, 3, selected ? TFT_GREEN : TFT_BLACK);
      display.setTextSize(readingMode ? 2 : 1);
      const int textY = y + (readingMode ? 3 : 3);
      if (checkableList()) {
        // Songs with lyrics in cyan; a check in the right-hand gutter for the songs on the play list; the selected
        // name, when too long for its row, scrolls right to left (a pause at each end).
        display.setTextColor(selected ? TFT_BLACK : item.lyrics ? TFT_CYAN : TFT_WHITE, selected ? TFT_GREEN : TFT_BLACK);
        display.setCursor(7, textY);
        const int length = static_cast<int>(utf8CharacterCount(item.title));
        int from = 0;
        if (selected && length > rowChars) {
          const int travel = length - rowChars, step = static_cast<int>((millis() - librarySelectedAt) / 250) % (travel + 16);
          from = constrain(step - 8, 0, travel);
        }
        printFont0Text(utf8Head(utf8From(item.title, from), rowChars));
        if (item.checked) {
          const uint16_t ink = selected ? TFT_BLACK : TFT_GREEN;
          const int my = y + (rowHeight - 13) / 2;
          for (int thick = 0; thick < 2; thick++) { display.drawLine(225, my + 6 + thick, 228, my + 9 + thick, ink); display.drawLine(228, my + 9 + thick, 233, my + 2 + thick, ink); }
        }
        continue;
      }
      display.setTextColor(selected ? TFT_BLACK : TFT_WHITE, selected ? TFT_GREEN : TFT_BLACK); display.setCursor(7, textY);
      printFont0Text(utf8Head(item.title, readingMode ? (item.resumeMs || item.liked ? 16 : 18) : (item.resumeMs || item.liked ? 34 : 37)));
      if (item.resumeMs) { display.setCursor(readingMode ? 222 : 222, textY); display.print(">"); }
      else if (item.liked) { display.setCursor(222, textY); display.print("*"); }
      display.setTextSize(1);
    }
  }
  display.setTextSize(1);
  display.setTextColor(TFT_DARKGREY, TFT_BLACK); display.setCursor(6, 123);
  if (checkableList()) display.print(uiText("RIGHT ADD  LEFT REMOVE  G0 BACK", "DROITE AJOUTE GAUCHE ENLEVE G0 RETOUR"));
  else display.print(libraryView == LibraryView::Albums ? uiText("LEFT/RIGHT PAGE  ENTER OPEN", "GAUCHE/DROITE PAGE ENTER") : uiText("UP/DOWN MOVE      ENTER OPEN", "HAUT/BAS BOUGER   ENTER OUVRIR"));
}

void drawLibrarySearch() {
  auto &display = uiCanvas; display.fillScreen(TFT_BLACK); drawHeader(uiText("SEARCH", "CHERCHER"));
  display.setTextColor(TFT_WHITE, TFT_BLACK); display.setCursor(6, 40); display.print(uiText("SONG OR ARTIST", "CHANSON OU ARTISTE"));
  display.fillRoundRect(5, 55, 230, 24, 4, TFT_DARKGREY); display.setTextColor(TFT_WHITE, TFT_DARKGREY); display.setCursor(10, 63); printFont0Text(utf8Tail(librarySearchText, 36));
  display.setTextColor(TFT_DARKGREY, TFT_BLACK); display.setCursor(6, 123); display.print(uiText("TYPE  ENTER SEARCH  MENU BACK", "TAPER ENTER CHERCHER MENU RETOUR"));
}

// Lyrics of the song playing from the card: its "<song>.lrc" (card sync puts it there), read once when the
// song starts. Times and lines only, about 3 KB for a song; a file past the caps isn't shown at all, since
// a song's lyrics shown in part would look like the rest is missing.
struct LyricLine { uint32_t ms; String text; };
std::vector<LyricLine> lyricLines;
int lyricShown = -1;
constexpr size_t kLyricMaxLines = 160;
constexpr size_t kLyricMaxBytes = 8192;

void clearLyrics() { std::vector<LyricLine>().swap(lyricLines); lyricShown = -1; }

void loadLyrics(const String &songPath) {
  clearLyrics();
  if (!sdReady || !songPath.endsWith(".mp3")) return;
  File file = SD.open(songPath.substring(0, songPath.length() - 4) + ".lrc", FILE_READ);
  if (!file) return;
  if (file.size() > kLyricMaxBytes) { file.close(); return; }
  try {
    while (file.available() && lyricLines.size() < kLyricMaxLines) {
      String line = file.readStringUntil('\n');
      line.trim();
      unsigned minutes = 0, seconds = 0, hundredths = 0;
      // [mm:ss.xx]text; [ar:..] and other tags don't parse and are skipped.
      if (line.length() < 10 || line[0] != '[' || sscanf(line.c_str(), "[%u:%u.%u]", &minutes, &seconds, &hundredths) != 3) continue;
      const int close = line.indexOf(']');
      const String text = line.substring(close + 1);
      if (text.isEmpty()) continue;
      lyricLines.push_back({(minutes * 60 + seconds) * 1000 + hundredths * 10, text});
    }
  } catch (const std::bad_alloc &) { clearLyrics(); }
  file.close();
}

// The line being sung: the last one whose time has come.
int currentLyric(uint32_t ms) {
  int found = -1;
  for (int index = 0; index < static_cast<int>(lyricLines.size()) && lyricLines[index].ms <= ms; index++) found = index;
  return found;
}

// Up to three lines of `text` at Font0 x2 (19 characters each), broken at spaces: 57 characters, more
// than any line in the kids' playlists (longest 52). A longer one ends in "~".
constexpr int kLyricRows = 3;
void wrapLyric(const String &text, String rows[kLyricRows]) {
  String rest = text;
  for (int row = 0; row < kLyricRows; row++) {
    rows[row] = "";
    if (rest.isEmpty()) continue;
    if (utf8CharacterCount(rest) <= 19) { rows[row] = rest; rest = ""; continue; }
    String head = utf8Head(rest, 19);
    const int space = head.lastIndexOf(' ');
    if (space > 4) head = head.substring(0, space);
    rows[row] = head;
    rest = rest.substring(head.length()); rest.trim();
  }
  if (!rest.isEmpty()) rows[kLyricRows - 1] = utf8Head(rows[kLyricRows - 1], 18) + "~";
}

String playModesText();

// Surprise me: a song the kid hasn't liked yet, and two answers as big as HOME's tiles: like it (Enter),
// or skip it (Right). A like puts it in the kid's liked songs, on the server, for PLAY LIKED.
void drawSurprise() {
  auto &display = uiCanvas; display.fillScreen(TFT_BLACK); drawHeader(uiText("SURPRISE ME", "SURPRENDS-MOI"));
  const auto *item = nowPlayingItem();
  if (!item) return;
  const auto state = media::state();
  const uint32_t position = media::positionSeconds();
  const uint32_t duration = item->seconds ? item->seconds : media::durationSeconds();
  // The song's name at x2, read at a glance; a longer one is cut with "~", never shrunk.
  display.setTextSize(2); display.setTextColor(TFT_WHITE, TFT_BLACK); display.setCursor(6, 24);
  printFont0Text(utf8CharacterCount(item->title) > 19 ? utf8Head(item->title, 18) + "~" : item->title);
  display.setTextSize(1); display.setTextColor(TFT_DARKGREY, TFT_BLACK); display.setCursor(6, 42); printFont0Text(utf8Head(item->detail, 38));
  display.drawRoundRect(6, 53, 228, 6, 2, TFT_DARKGREY);
  if (duration) display.fillRoundRect(7, 54, std::min<uint64_t>(226, 226ULL * position / duration), 4, 1, TFT_GREEN);
  display.setCursor(6, 63);
  if (vibeRefill) { display.setTextColor(TFT_YELLOW, TFT_BLACK); display.print(uiText("FINDING SONGS...", "JE CHERCHE...")); }
  else if (vibeNotice.length()) { display.setTextColor(TFT_RED, TFT_BLACK); printFont0Text(utf8Head(vibeNotice, 30)); }
  else if (state == media::State::Failed) { display.setTextColor(TFT_RED, TFT_BLACK); display.print(failureText(media::failure())); }
  else {
    display.setTextColor(TFT_YELLOW, TFT_BLACK);
    display.print(state == media::State::Connecting ? uiText("BUFFERING", "CHARGEMENT") : state == media::State::Paused ? uiText("PAUSED", "EN PAUSE") : state == media::State::Playing ? uiText("PLAYING", "LECTURE") : uiText("STOPPED", "ARRET"));
  }
  if (sleepTimer.on) {
    display.setCursor(102, 63); display.setTextColor(TFT_CYAN, TFT_BLACK);
    display.print(uiText("SLEEP ", "DODO ")); display.print(clockText(sleepTimer.leftSeconds(millis())));
  }
  display.setCursor(190, 63); display.setTextColor(TFT_DARKGREY, TFT_BLACK); display.printf("VOL %u", mediaLevel);
  // Like turns yellow once liked (Enter again takes it back); skip stays grey.
  for (int tile = 0; tile < 2; tile++) {
    const int x = 6 + tile * 117, y = 76;
    const bool liked = tile == 0 && item->liked;
    const uint16_t paper = liked ? TFT_YELLOW : TFT_DARKGREY, ink = liked ? TFT_BLACK : TFT_WHITE;
    display.fillRoundRect(x, y, 111, 36, 4, paper);
    const String word = tile == 0 ? (liked ? uiText("LIKED", "AIMÉE") : uiText("LIKE", "J'AIME")) : uiText("SKIP", "PASSER");
    const String key = tile == 0 ? "ENTER" : uiText("RIGHT", "DROITE");
    display.setTextSize(2); display.setTextColor(ink, paper);
    display.setCursor(x + (111 - static_cast<int>(utf8CharacterCount(word)) * 12) / 2, y + 5); printFont0Text(word);
    display.setTextSize(1); display.setTextColor(liked ? TFT_BLACK : TFT_LIGHTGREY, paper);
    display.setCursor(x + (111 - static_cast<int>(key.length()) * 6) / 2, y + 25); display.print(key);
  }
  display.setTextColor(TFT_DARKGREY, TFT_BLACK); display.setCursor(6, 123);
  display.print(uiText("SPACE PAUSE  T TIMER  S STOP", "ESPACE PAUSE  T MINUTERIE  S STOP"));
}

void drawNowPlaying() {
  if (playSource == PlaySource::Surprise && queueCollection == library::Collection::Music) { drawSurprise(); return; }
  auto &display = uiCanvas; display.fillScreen(TFT_BLACK); drawHeader(queueCollection == library::Collection::Books ? uiText("BOOKS", "LIVRES") : uiText("MUSIC", "MUSIQUE"));
  const auto *item = nowPlayingItem();
  if (!item) return;
  const auto state = media::state();
  const uint32_t position = media::positionSeconds();
  const uint32_t duration = item->seconds ? item->seconds : media::durationSeconds();
  int stateY = 92;
  if (lyricsWanted && !lyricLines.empty()) {
    // Lyrics: the line being sung at Font0 x2 on up to three rows, the next line x1 grey under it. The
    // title shares its row with the play state, a thin bar shows where the song is, the times give way.
    display.setTextColor(TFT_DARKGREY, TFT_BLACK); display.setCursor(6, 24); printFont0Text(utf8Head(item->title, 27));
    display.drawRoundRect(6, 35, 228, 6, 2, TFT_DARKGREY);
    if (duration) display.fillRoundRect(7, 36, std::min<uint64_t>(226, 226ULL * position / duration), 4, 1, TFT_GREEN);
    lyricShown = currentLyric(media::positionMs());
    String rows[kLyricRows];
    if (lyricShown >= 0) wrapLyric(lyricLines[lyricShown].text, rows);
    display.setTextSize(2); display.setTextColor(TFT_WHITE, TFT_BLACK);
    for (int row = 0; row < kLyricRows; row++) { display.setCursor(6, 45 + row * 18); printFont0Text(rows[row]); }
    display.setTextSize(1);
    const int after = lyricShown + 1;
    const String modes = playModesText();
    if (after < static_cast<int>(lyricLines.size())) { display.setTextColor(TFT_DARKGREY, TFT_BLACK); display.setCursor(6, 100); printFont0Text(utf8Head(lyricLines[after].text, modes.length() ? 37 - modes.length() : 38)); }
    if (modes.length()) { display.setTextColor(TFT_CYAN, TFT_BLACK); display.setCursor(234 - static_cast<int>(modes.length()) * 6, 100); display.print(modes); }
    stateY = 24;
  } else {
    display.setTextColor(TFT_WHITE, TFT_BLACK); display.setCursor(6, 28); printFont0Text(utf8Head(item->title, 38));
    display.setTextColor(TFT_DARKGREY, TFT_BLACK); display.setCursor(6, 42);
    if (vibeFromCard && playSource == PlaySource::Liked && item->onCard) { display.setTextColor(TFT_CYAN, TFT_BLACK); display.print(uiText("NO SERVER: SONGS FROM YOUR CARD", "PAS DE SERVEUR: TA CARTE")); }
    else printFont0Text(utf8Head(item->detail, 38));
    display.drawRoundRect(6, 60, 228, 8, 3, TFT_DARKGREY);
    if (duration) display.fillRoundRect(7, 61, std::min<uint64_t>(226, 226ULL * position / duration), 6, 2, TFT_GREEN);
    display.setTextColor(TFT_WHITE, TFT_BLACK); display.setCursor(6, 74); display.print(clockText(position));
    const String total = clockText(duration); display.setCursor(234 - static_cast<int>(total.length()) * 6, 74); display.print(total);
    const String modes = playModesText();
    if (modes.length()) { display.setTextColor(TFT_CYAN, TFT_BLACK); display.setCursor(120 - static_cast<int>(modes.length()) * 3, 74); display.print(modes); }
  }
  const bool lyricsShown = lyricsWanted && !lyricLines.empty();
  display.setCursor(lyricsShown ? 174 : 6, stateY);
  if (state == media::State::Failed) { display.setTextColor(TFT_RED, TFT_BLACK); display.print(failureText(media::failure())); }
  else {
    display.setTextColor(TFT_YELLOW, TFT_BLACK);
    display.print(state == media::State::Connecting ? uiText("BUFFERING", "CHARGEMENT") : state == media::State::Paused ? uiText("PAUSED", "EN PAUSE") : state == media::State::Playing ? uiText("PLAYING", "LECTURE") : uiText("STOPPED", "ARRET"));
  }
  // With lyrics, the sleep timer, like and volume share the first hint row, whose hint gets shorter.
  const int infoY = lyricsShown ? 110 : stateY;
  if (sleepTimer.on) {
    display.setCursor(lyricsShown ? 102 : 72, infoY); display.setTextColor(TFT_CYAN, TFT_BLACK);
    display.print(uiText("SLEEP ", "DODO ")); display.print(clockText(sleepTimer.leftSeconds(millis())));
  }
  display.setCursor(lyricsShown ? 190 : 178, infoY); display.setTextColor(TFT_DARKGREY, TFT_BLACK); display.printf("VOL %u", mediaLevel);
  if (item->liked) { display.setCursor(lyricsShown ? 178 : 160, infoY); display.setTextColor(TFT_YELLOW, TFT_BLACK); display.print("*"); }
  display.setTextColor(TFT_DARKGREY, TFT_BLACK);
  display.setCursor(6, 110);
  const bool lyricsHere = queueCollection == library::Collection::Music && !lyricLines.empty();
  // The music player's first hint line takes turns, 3 s each, with the modes' keys: both don't fit.
  const bool modesHint = queueCollection == library::Collection::Music && millis() / 3000 % 2 == 1;
  if (lyricsShown) display.print(uiText("LEFT/RIGHT SONG", "GAUCHE/DROITE"));
  else if (modesHint) display.print(uiText("M MIX  R REPEAT  D DELETE", "M MELANGER  R REPETER  E EFFACER"));
  else if (lyricsHere) display.print(uiText("LEFT/RIGHT SONG UP/DOWN VOL L LYRICS", "GAUCHE/DROITE HAUT/BAS VOL P PAROLES"));
  else display.print(queueCollection == library::Collection::Books ? uiText("LEFT/RIGHT 30s    UP/DOWN VOL", "GAUCHE/DROITE 30s HAUT/BAS VOL") : uiText("LEFT/RIGHT SONG   UP/DOWN VOL", "GAUCHE/DROITE     HAUT/BAS VOL"));
  if (deleteAsked) {
    display.fillRect(0, 106, 240, 29, TFT_RED);
    display.setTextColor(TFT_WHITE, TFT_RED);
    display.setCursor(6, 110); display.print(uiText("DELETE THIS SONG FROM THE CARD?", "EFFACER CETTE CHANSON DE LA CARTE?"));
    display.setCursor(6, 123); display.print(uiText("ENTER YES    OTHER KEY NO", "ENTER OUI    AUTRE TOUCHE NON"));
    return;
  }
  display.setCursor(6, 123);
  if (lyricsShown) display.print(uiText("ENTER PAUSE  L LYRICS  S STOP", "ENTER PAUSE  P PAROLES  S STOP"));
  else display.print(queueCollection == library::Collection::Books ? uiText("ENTER PAUSE  T TIMER  S STOP", "ENTER PAUSE  T MINUTERIE  S STOP") : uiText("ENTER PAUSE F FAVOURITE T TIMER S STOP", "ENTER PAUSE A AIME T MINUTERIE S STOP"));
}

void drawSystem() {
  auto &display = uiCanvas; display.fillScreen(TFT_BLACK); drawHeader("SYSTEM");
  display.setTextSize(1);
  int y = 24;
  for (const os::Owner owner : {os::Owner::Ui, os::Owner::Chat, os::Owner::Music, os::Owner::Books}) {
    display.setTextColor(TFT_WHITE, TFT_BLACK); display.setCursor(6, y); display.print(os::name(owner));
    display.setTextColor(TFT_YELLOW, TFT_BLACK); display.setCursor(66, y); display.print(os::used(owner) / 1024); display.print("K");
    if (os::budget(owner)) { display.print(" / "); display.print(os::budget(owner) / 1024); display.print("K"); }
    display.setTextColor(TFT_DARKGREY, TFT_BLACK); display.setCursor(180, y); display.print(os::stateName(os::state(owner)));
    y += 12;
  }
  display.setTextColor(TFT_WHITE, TFT_BLACK);
  display.setCursor(6, y + 2); display.print("FREE "); display.print(ESP.getFreeHeap() / 1024); display.print("K  LARGEST "); display.print(ESP.getMaxAllocHeap() / 1024); display.print("K");
  display.setCursor(6, y + 14); display.print("LOWEST "); display.print(ESP.getMinFreeHeap() / 1024); display.print("K  SECURE "); display.print(os::secureHeld() ? "IN USE" : "IDLE");
  display.setCursor(6, y + 26);
  if (os::faultCount()) { display.setTextColor(TFT_RED, TFT_BLACK); display.print(String(os::lastFault()).substring(0, 38)); }
  else { display.setTextColor(TFT_DARKGREY, TFT_BLACK); display.print(uiText("NO FAULTS", "AUCUNE ERREUR")); }
  if (os::uncountedBlocks() || os::refusedAllocations()) {
    display.setTextColor(TFT_YELLOW, TFT_BLACK); display.setCursor(6, y + 38);
    display.print("UNCOUNTED "); display.print(os::uncountedBlocks()); display.print(" REFUSED "); display.print(os::refusedAllocations());
  }
  display.setTextColor(TFT_DARKGREY, TFT_BLACK); display.setCursor(6, 123); display.print(uiText("LEFT BACK", "GAUCHE RETOUR"));
}

// R/C's car seen from above, front up, with what is being sent: an arrow for driving and sliding, two
// curved marks for spinning. Drawn with lines so it reads the same in both languages.
void drawRemoteCar(int centreX, int centreY, const CarMsgDrive &drive, uint16_t colour) {
  auto &display = uiCanvas;
  display.drawRoundRect(centreX - 11, centreY - 16, 22, 32, 4, colour);
  for (const int side : {-1, 1}) for (const int end : {-1, 1}) display.fillRect(centreX + side * 14 - 2, centreY + end * 10 - 5, 5, 10, colour);
  const int dx = drive.right > 0 ? 1 : drive.right < 0 ? -1 : 0, dy = drive.forward > 0 ? -1 : drive.forward < 0 ? 1 : 0;
  if (dx || dy) {
    const int tipX = centreX + dx * 26, tipY = centreY + dy * 28;
    const int baseX = centreX + dx * 18, baseY = centreY + dy * 20;
    display.fillTriangle(tipX, tipY, baseX - dy * 7, baseY + dx * 7, baseX + dy * 7, baseY - dx * 7, TFT_GREEN);
  }
  if (drive.turn) {
    const int way = drive.turn > 0 ? 1 : -1;  // clockwise seen from above
    // Past the front and the back, clear of the driving arrow: the front moves right, the back left.
    for (const int end : {-1, 1}) {
      const int y = centreY + end * 34, head = end < 0 ? way : -way, tip = centreX + 9 * head;
      display.drawLine(centreX - 8, y, centreX + 8, y, TFT_GREEN);
      display.fillTriangle(tip, y, tip - 5 * head, y - 4, tip - 5 * head, y + 4, TFT_GREEN);
    }
  }
}

void drawRemote() {
  auto &display = uiCanvas; display.fillScreen(TFT_BLACK); drawHeader("R/C");
  remoteDrawnAt = millis();
  const uint32_t now = millis();
  display.setTextSize(2);
  if (!espNowActive) {
    display.setTextColor(TFT_RED, TFT_BLACK); display.setCursor(6, 28); display.print(uiText("RADIO OFF", "RADIO COUPEE"));
    display.setTextSize(1); display.setTextColor(TFT_WHITE, TFT_BLACK); display.setCursor(6, 52);
    display.print(uiText("STOP THE MUSIC, THEN WAIT A BIT", "ARRETE LA MUSIQUE ET ATTENDS"));
    display.setTextColor(TFT_DARKGREY, TFT_BLACK); display.setCursor(6, 123); display.print(uiText("MENU BACK", "MENU RETOUR"));
    return;
  }
  const remote::View view = remoteCar.view(now);
  if (view == remote::View::Searching) {
    uint8_t channel = 0; wifi_second_chan_t second = WIFI_SECOND_CHAN_NONE; esp_wifi_get_channel(&channel, &second);
    display.setTextColor(TFT_YELLOW, TFT_BLACK); display.setCursor(6, 28); display.print(uiText("LOOKING FOR THE CAR", "JE CHERCHE L'AUTO"));
    display.setTextSize(1); display.setTextColor(TFT_WHITE, TFT_BLACK); display.setCursor(6, 52);
    display.print(uiText("TURN THE CAR ON AND KEEP IT CLOSE", "ALLUME L'AUTO, GARDE-LA PRES"));
    display.setTextColor(TFT_DARKGREY, TFT_BLACK); display.setCursor(6, 66);
    display.print(uiText("WI-FI CHANNEL ", "CANAL WI-FI ")); display.print(channel);
    display.setCursor(6, 123); display.print(uiText("MENU BACK", "MENU RETOUR"));
    return;
  }
  if (view == remote::View::Choosing) {
    display.setTextColor(TFT_WHITE, TFT_BLACK); display.setCursor(6, 24); display.print(uiText("PICK A CAR", "CHOISIS L'AUTO"));
    for (int index = 0; index < remoteCar.carCount(); index++) {
      const bool selected = index == remoteCar.selection();
      const int y = 44 + index * 18;
      if (selected) display.fillRect(0, y - 2, 240, 18, TFT_DARKGREEN);
      display.setTextColor(TFT_WHITE, selected ? TFT_DARKGREEN : TFT_BLACK); display.setCursor(6, y); display.print(remoteCar.carAt(index).name);
    }
    display.setTextSize(1); display.setTextColor(TFT_DARKGREY, TFT_BLACK); display.setCursor(6, 123);
    display.print(uiText("UP/DOWN  ENTER OK  MENU BACK", "HAUT/BAS  ENTER OK  MENU RETOUR"));
    return;
  }
  const remote::Car &car = *remoteCar.car();
  const CarMsgDrive &drive = remoteCar.lastDrive();
  const bool moving = drive.forward || drive.right || drive.turn;
  display.setTextColor(TFT_WHITE, TFT_BLACK); display.setCursor(6, 26); display.print(car.name);
  if (view == remote::View::Driving) {
    display.setTextColor(TFT_GREEN, TFT_BLACK); display.setCursor(6, 46); display.print(moving ? uiText("DRIVING", "ROULE") : uiText("READY", "PRETE"));
    display.setTextColor(TFT_WHITE, TFT_BLACK); display.setCursor(6, 68); display.print(uiText("SPEED ", "VITESSE ")); display.print(remoteCar.speed());
    const int barsX = 6 + (frenchUi ? 9 : 7) * 12 + 6;
    for (int step = 1; step <= remote::kSpeedSteps; step++) {
      const int height = 4 + step * 2;
      if (step <= remoteCar.speed()) display.fillRect(barsX + (step - 1) * 11, 82 - height, 8, height, TFT_GREEN);
      else display.drawRect(barsX + (step - 1) * 11, 82 - height, 8, height, TFT_DARKGREY);
    }
    // The car stops by itself under 15 cm (acebott-car carcore kObstacleStopCm).
    const uint8_t cm = car.obstacleCm;
    display.setTextColor(cm == 255 ? TFT_DARKGREY : cm < 15 ? TFT_RED : cm < 30 ? TFT_YELLOW : TFT_WHITE, TFT_BLACK); display.setCursor(6, 90);
    if (cm == 255) display.print(uiText("NOTHING AHEAD", "RIEN DEVANT"));
    else { display.print(uiText("AHEAD ", "DEVANT ")); display.print(cm); display.print(" CM"); }
  } else {
    const bool lost = view == remote::View::Lost;
    display.setTextColor(lost ? TFT_RED : TFT_YELLOW, TFT_BLACK); display.setCursor(6, 46);
    display.print(lost ? uiText("CAR LOST", "AUTO PERDUE") : uiText("BUSY", "OCCUPEE"));
    display.setTextSize(1); display.setTextColor(TFT_WHITE, TFT_BLACK); display.setCursor(6, 68);
    display.print(lost ? uiText("TURN IT ON OR COME CLOSER", "ALLUME-LA OU APPROCHE-TOI") : uiText("ANOTHER REMOTE IS DRIVING IT", "UNE AUTRE MANETTE LA CONDUIT"));
  }
  drawRemoteCar(210, 66, view == remote::View::Driving ? drive : CarMsgDrive{}, view == remote::View::Driving ? TFT_WHITE : TFT_DARKGREY);
  display.setTextSize(1); display.setTextColor(TFT_DARKGREY, TFT_BLACK);
  display.setCursor(6, 112); display.print(uiText("ARROWS DRIVE  A D SLIDE  SPACE HORN", "FLECHES ROULE  A D COTE  ESPACE KLAXON"));
  display.setCursor(6, 123); display.print(uiText("1-5 SPEED  MENU BACK", "1-5 VITESSE  MENU RETOUR"));
}

void openAlarmSoundPicker();
void beginAlarmSong();
void stopAlarmSong();
void stopMorningAudio();
void morningAfterAlarm(uint8_t alarmHour);
void drawMorning();
void drawAgenda();

// The clock apps. Their screens are navigation screens: the arrows need no Fn, and digits type times.
enum class Ringing : uint8_t { None, Alarm, ScreenTime, Timer };
Ringing ringingNow() {
  if (alarmRinging) return Ringing::Alarm;
  if (screenTime.countdown.state == clockapps::Countdown::State::Ringing) return Ringing::ScreenTime;
  if (timerCountdown.state == clockapps::Countdown::State::Ringing) return Ringing::Timer;
  return Ringing::None;
}

bool isClockScreen() {
  return screenMode == ScreenMode::Timer || screenMode == ScreenMode::Alarm || screenMode == ScreenMode::ScreenTime || screenMode == ScreenMode::Stopwatch;
}

// The time to show: there always is one, in every tier (clockTier() says how far to trust it).
bool wallClock(struct tm &value) { return getLocalTime(&value, 10); }
// The time alarms ring by: synced, or kept by the chip since a sync. Never a guess after a power loss, which is
// behind by however long the device was off and would ring at a wrong hour.
bool alarmClock(struct tm &value) { return clocktrust::alarmsRing(clockTrust, clockNowS()) && getLocalTime(&value, 10); }

// Smart alarms (docs/smart-alarms.md): the kid's school days, read from the card at boot and after each download.
// Empty with no card or no table: SCHOOL alarms then ring Monday to Friday.
schooldays::Table schoolDays;
long wallDay(const struct tm &value) { return schooldays::civilDay(value.tm_year + 1900, value.tm_mon + 1, value.tm_mday); }
int32_t alarmMinutesUntil(const struct tm &value, int *next = nullptr) {
  return alarms.minutesUntil(value.tm_wday, value.tm_hour, value.tm_min, next, wallDay(value), &schoolDays);
}
String schoolReason(long day);
bool alarmsDue(const struct tm &value) { return alarms.due(value.tm_wday, value.tm_yday, value.tm_hour, value.tm_min, wallDay(value), &schoolDays); }
// The time the parents' quiet-time rules read: exact on a recent sync, 10 minutes late on a stale clock, and
// none at all when the clock is unknown or over 72 h old (docs/morning-overview.md).
bool ruleClock(struct tm &value) {
  int64_t ruleNow = 0;
  if (!clocktrust::rulesTime(clockTrust, clockNowS(), ruleNow)) return false;
  const time_t at = static_cast<time_t>(ruleNow);
  return localtime_r(&at, &value) != nullptr;
}

String alarmTimeText(uint8_t hour, uint8_t minute) {
  char text[12];
  if (frenchUi) snprintf(text, sizeof(text), "%02u:%02u", hour, minute);
  else snprintf(text, sizeof(text), "%u:%02u %s", hour % 12 == 0 ? 12u : hour % 12u, minute, hour < 12 ? "AM" : "PM");
  return text;
}

// The time of the alarm that rang last, for the ring screen.
String ringingAlarmText() {
  if (alarms.ringing < 0 || alarms.ringing >= alarms.count) return "";
  const clockapps::AlarmEntry &entry = alarms.entries[alarms.ringing];
  // The time it rang: a SCHOOL alarm moved earlier for an event shows that time, not the one it is set for.
  struct tm now{};
  const int at = wallClock(now) ? entry.ringMinute(wallDay(now), now.tm_wday, &schoolDays) : -1;
  return at >= 0 ? alarmTimeText(at / 60, at % 60) : alarmTimeText(entry.hour, entry.minute);
}

String clockLine() {
  const uint32_t now = millis();
  if (screenTime.countdown.state == clockapps::Countdown::State::Running || screenTime.countdown.state == clockapps::Countdown::State::Paused)
    return String(uiText("SCREEN TIME ", "TEMPS D'ECRAN ")) + clockText(screenTime.countdown.leftSeconds(now)) + uiText(" LEFT", "");
  if (timerCountdown.state == clockapps::Countdown::State::Running) return String(uiText("TIMER ", "MINUTEUR ")) + clockText(timerCountdown.leftSeconds(now));
  if (alarms.snoozed) return uiText("ALARM SNOOZED", "REVEIL REPORTE");
  return "";
}

void centerText(const String &text, int y, uint8_t size, uint16_t colour, uint16_t background) {
  auto &display = uiCanvas;
  display.setTextSize(size); display.setTextColor(colour, background);
  display.setCursor((240 - static_cast<int>(text.length()) * 6 * size) / 2, y); display.print(text); display.setTextSize(1);
}

void drawFooter(const char *first, const char *second) {
  auto &display = uiCanvas; display.setTextSize(1); display.setTextColor(TFT_DARKGREY, TFT_BLACK);
  if (first && *first) { display.setCursor(6, 112); display.print(first); }
  display.setCursor(6, 123); display.print(second);
}

void drawTimer() {
  auto &display = uiCanvas; display.fillScreen(TFT_BLACK); drawHeader(uiText("TIMER", "MINUTEUR"));
  using State = clockapps::Countdown::State;
  const State state = timerCountdown.state;
  centerText(clockText(timerCountdown.leftSeconds(millis())), 30, 4, state == State::Running ? TFT_GREEN : state == State::Paused ? TFT_YELLOW : TFT_WHITE, TFT_BLACK);
  if (state == State::Running) {
    centerText(uiText("RUNNING", "EN COURS"), 72, 2, TFT_GREEN, TFT_BLACK);
    drawFooter(uiText("KEEPS GOING IN OTHER APPS", "CONTINUE DANS LES AUTRES APPS"), uiText("ENTER PAUSE        DEL RESET", "ENTER PAUSE        DEL REMETTRE"));
  } else if (state == State::Paused) {
    centerText(uiText("PAUSED", "EN PAUSE"), 72, 2, TFT_YELLOW, TFT_BLACK);
    drawFooter("", uiText("ENTER CONTINUE     DEL RESET", "ENTER REPRENDRE    DEL REMETTRE"));
  } else {
    centerText(timerCountdown.durationMs ? uiText("READY", "PRET") : uiText("TYPE A TIME", "TAPE UN TEMPS"), 72, 2, TFT_WHITE, TFT_BLACK);
    drawFooter(uiText("0-9 TYPE   < > PRESET   ^v 1 MIN", "0-9 TAPER  < > CHOIX   ^v 1 MIN"), uiText("ENTER START        DEL CLEAR", "ENTER DEMARRER     DEL EFFACER"));
  }
}

void drawScreenTime() {
  auto &display = uiCanvas; display.fillScreen(TFT_BLACK); drawHeader(uiText("SCREEN TIME", "TEMPS D'ECRAN"));
  using State = clockapps::Countdown::State;
  const State state = screenTime.countdown.state;
  if (state == State::Idle) {
    centerText(String(screenTime.countdown.durationMs / 60000) + " MIN", 30, 4, TFT_WHITE, TFT_BLACK);
    centerText(uiText("ENTER TO START", "ENTER: DEMARRER"), 72, 2, TFT_GREEN, TFT_BLACK);
    drawFooter("", uiText("ARROWS CHANGE THE TIME", "FLECHES: CHANGER LE TEMPS"));
    return;
  }
  const uint32_t left = screenTime.countdown.leftMs(millis());
  const uint16_t colour = state == State::Paused ? TFT_YELLOW : left <= 60000 ? TFT_RED : left <= 5 * 60000u ? TFT_YELLOW : TFT_GREEN;
  centerText(clockText(screenTime.countdown.leftSeconds(millis())), 30, 4, colour, TFT_BLACK);
  centerText(state == State::Paused ? uiText("PAUSED", "EN PAUSE") : uiText("TIME LEFT", "TEMPS RESTANT"), 72, 2, colour, TFT_BLACK);
  drawFooter(uiText("KEEPS GOING IN OTHER APPS", "CONTINUE DANS LES AUTRES APPS"),
             state == State::Paused ? uiText("ENTER CONTINUE     DEL STOP", "ENTER REPRENDRE    DEL ARRETER") : uiText("ENTER PAUSE        DEL STOP", "ENTER PAUSE        DEL ARRETER"));
}

// The alarm list: one row an alarm, its time at x2 and two switches, Monday to Friday and the
// weekend; a last row adds one while there is room. The cursor is a box around one cell.
constexpr int kAlarmRowsTop = 32;
constexpr int kAlarmRowHeight = 19;
constexpr int kAlarmWeekdaysX = 126;
constexpr int kAlarmWeekendsX = 174;
constexpr int kAlarmSoundX = 218;

// A song's name from its path on the card: the file name without .mp3.
String alarmSongTitle(const String &path) {
  String title = path.substring(path.lastIndexOf('/') + 1);
  if (title.endsWith(".mp3")) title.remove(title.length() - 4);
  // Card sync's "007 Title - Artist": the number means nothing on the alarm, nor a ringtone's "- Android".
  if (title.length() > 4 && isdigit(title[0]) && isdigit(title[1]) && isdigit(title[2]) && title[3] == ' ') title.remove(0, 4);
  if (path.indexOf("/Sonneries/") >= 0 && title.lastIndexOf(" - ") > 0) title.remove(title.lastIndexOf(" - "));
  return title;
}

int alarmRowCount() { return alarms.count + (alarms.count < clockapps::kMaxAlarms ? 1 : 0); }
bool alarmOnAddRow() { return alarmRow >= alarms.count; }

// A switch: outlined when off, a check on green when on, on cyan for SCHOOL (v0.71, by the kid's school days).
void drawAlarmSwitch(int centreX, int y, bool on, bool selected, bool school = false) {
  auto &display = uiCanvas;
  const int left = centreX - 8;
  if (on) {
    display.fillRect(left, y, 16, 16, school ? TFT_CYAN : TFT_GREEN);
    // A check mark, drawn: Font0 has none that reads at this size.
    for (int thick = 0; thick < 2; thick++) {
      display.drawLine(left + 3, y + 8 + thick, left + 6, y + 11 + thick, TFT_BLACK);
      display.drawLine(left + 6, y + 11 + thick, left + 12, y + 4 + thick, TFT_BLACK);
    }
  } else display.drawRect(left, y, 16, 16, TFT_DARKGREY);
  if (selected) {
    const uint16_t colour = millis() - alarmBumpAt < kHomeBumpMs ? TFT_RED : TFT_YELLOW;
    display.drawRect(left - 3, y - 2, 22, 20, colour); display.drawRect(left - 2, y - 1, 20, 18, colour);
  }
}

// The sound cell: a drawn note, on green when the alarm plays a song, outlined for the beeps.
void drawAlarmSound(int centreX, int y, bool song, bool selected) {
  auto &display = uiCanvas;
  const int left = centreX - 8;
  const uint16_t ink = song ? TFT_BLACK : TFT_DARKGREY;
  if (song) display.fillRect(left, y, 16, 16, TFT_GREEN); else display.drawRect(left, y, 16, 16, TFT_DARKGREY);
  display.fillCircle(left + 6, y + 11, 2, ink);
  display.drawLine(left + 8, y + 11, left + 8, y + 3, ink);
  display.drawLine(left + 8, y + 3, left + 12, y + 5, ink);
  if (selected) {
    const uint16_t colour = millis() - alarmBumpAt < kHomeBumpMs ? TFT_RED : TFT_YELLOW;
    display.drawRect(left - 3, y - 2, 22, 20, colour); display.drawRect(left - 2, y - 1, 20, 18, colour);
  }
}

void drawAlarm() {
  auto &display = uiCanvas; display.fillScreen(TFT_BLACK); drawHeader(uiText("ALARM", "REVEIL"));
  const bool bumping = millis() - alarmBumpAt < kHomeBumpMs;
  display.setTextSize(1); display.setTextColor(TFT_DARKGREY, TFT_BLACK);
  if (alarms.count) {
    const char *weekdays = uiText("MON-FRI", "LUN-VEN"), *weekends = uiText("SAT-SUN", "SAM-DIM"), *sound = uiText("SOUND", "SON");
    display.setCursor(kAlarmWeekdaysX - static_cast<int>(strlen(weekdays)) * 3, 22); display.print(weekdays);
    display.setCursor(kAlarmWeekendsX - static_cast<int>(strlen(weekends)) * 3, 22); display.print(weekends);
    display.setCursor(kAlarmSoundX - static_cast<int>(strlen(sound)) * 3, 22); display.print(sound);
  }
  for (int row = 0; row < alarmRowCount(); row++) {
    const int y = kAlarmRowsTop + row * kAlarmRowHeight;
    const bool selectedRow = row == alarmRow;
    display.setTextSize(2);
    if (row >= alarms.count) {
      const String add = uiText("+ NEW ALARM", "+ NOUVEAU REVEIL");
      if (selectedRow) {
        display.fillRect(2, y - 1, static_cast<int>(add.length()) * 12 + 8, 18, bumping ? TFT_RED : TFT_YELLOW);
        display.setTextColor(TFT_BLACK, bumping ? TFT_RED : TFT_YELLOW);
      } else display.setTextColor(TFT_DARKGREY, TFT_BLACK);
      display.setCursor(6, y + 1); display.print(add);
      continue;
    }
    const clockapps::AlarmEntry &entry = alarms.entries[row];
    // While typing, the cell shows the digits as typed, HH:MM from 00:00; red once four digits make no time.
    const bool typing = selectedRow && alarmTyped.active();
    char typed[6];
    snprintf(typed, sizeof(typed), "%02u:%02u", static_cast<unsigned>(alarmTyped.digits / 100), static_cast<unsigned>(alarmTyped.digits % 100));
    const String time = typing ? String(typed) : alarmTimeText(entry.hour, entry.minute);
    const uint16_t timeColour = entry.on() ? TFT_GREEN : TFT_DARKGREY;
    if (selectedRow && alarmColumn == AlarmColumn::Time) {
      const uint16_t box = bumping || (typing && alarmTyped.full() && !alarmTyped.valid()) ? TFT_RED : typing ? TFT_CYAN : TFT_YELLOW;
      display.fillRect(2, y - 1, static_cast<int>(time.length()) * 12 + 8, 18, box);
      display.setTextColor(TFT_BLACK, box);
    } else display.setTextColor(timeColour, TFT_BLACK);
    display.setCursor(6, y + 1); display.print(time);
    drawAlarmSwitch(kAlarmWeekdaysX, y, entry.weekdays, selectedRow && alarmColumn == AlarmColumn::Weekdays, entry.school);
    drawAlarmSwitch(kAlarmWeekendsX, y, entry.weekends, selectedRow && alarmColumn == AlarmColumn::Weekends);
    drawAlarmSound(kAlarmSoundX, y, alarmSounds[row].length() > 0, selectedRow && alarmColumn == AlarmColumn::Sound);
  }
  display.setTextSize(1);
  // The line above the keys: what the clock allows, then the snooze, then the next ring.
  struct tm now{};
  char status[48] = "";
  uint16_t statusColour = TFT_WHITE;
  if (alarmTyped.active() && !alarmOnAddRow()) {
    // What Enter would set, or why it can't.
    if (alarmTyped.valid()) {
      snprintf(status, sizeof(status), "%s%s", uiText("ENTER SETS ", "ENTER: "), alarmTimeText(alarmTyped.hour(), alarmTyped.minute()).c_str());
      statusColour = TFT_GREEN;
    } else if (alarmTyped.full()) {
      snprintf(status, sizeof(status), "%s", uiText("NOT A TIME: DEL UNDOES A DIGIT", "PAS UNE HEURE: DEL EFFACE"));
      statusColour = TFT_RED;
    } else snprintf(status, sizeof(status), "%s", uiText("KEEP TYPING: 0730 IS 7:30 AM", "CONTINUE: 0730 DONNE 07:30"));
  } else if (alarmColumn == AlarmColumn::Weekdays && !alarmOnAddRow() && alarms.entries[alarmRow].weekdays) {
    // What the weekday switch does, and that Enter has one more state.
    if (!alarms.entries[alarmRow].school) snprintf(status, sizeof(status), "%s", uiText("ENTER AGAIN: SCHOOL DAYS ONLY", "ENTER ENCORE: JOURS D'ECOLE"));
    else if (schoolDays.empty()) snprintf(status, sizeof(status), "%s", uiText("SCHOOL DAYS: NO CALENDAR, MON-FRI", "JOURS D'ECOLE: PAS DE CALENDRIER"));
    else snprintf(status, sizeof(status), "%s", uiText("SCHOOL DAYS, FROM THE CALENDAR", "JOURS D'ECOLE, SELON LE CALENDRIER"));
    statusColour = TFT_CYAN;
  } else if (alarmColumn == AlarmColumn::Sound && !alarmOnAddRow()) {
    // The song's name can hold accents: drawn below, through printFont0Text.
    statusColour = alarmSounds[alarmRow].length() ? TFT_GREEN : TFT_WHITE;
  } else if (!alarmClock(now)) {
    // The battery ran out or the device was off: alarms are kept, and ring once Wi-Fi gives the time back.
    snprintf(status, sizeof(status), "%s", uiText("TIME UNKNOWN: RINGS AFTER WI-FI", "HEURE INCONNUE: SONNE APRES WI-FI"));
    statusColour = TFT_RED;
  } else if (alarms.snoozed) {
    const uint32_t left = alarms.snoozeUntil - millis();
    snprintf(status, sizeof(status), "%s%u MIN", uiText("SNOOZED, RINGS AGAIN IN ", "REPORTE, SONNE DANS "), static_cast<unsigned>((left + 59999) / 60000));
    statusColour = TFT_YELLOW;
  } else {
    int next = -1;
    const int32_t minutes = alarmMinutesUntil(now, &next);
    // On a clock the chip kept since its last sync, the times are marked as estimates (~), not refused.
    const char *mark = clockTier() == clocktrust::Tier::Estimated ? "~" : "";
    if (minutes < 0) snprintf(status, sizeof(status), "%s", alarms.count ? uiText("NO ALARM IS ON", "AUCUN REVEIL ACTIF") : "");
    else if (minutes >= 2 * 1440) snprintf(status, sizeof(status), "%s%s%d %s", mark, uiText("NEXT RINGS IN ", "PROCHAIN DANS "), static_cast<int>(minutes / 1440), uiText("DAYS", "JOURS"));
    else if (minutes >= 60) snprintf(status, sizeof(status), "%s%s%d H %d MIN", mark, uiText("NEXT RINGS IN ", "PROCHAIN DANS "), static_cast<int>(minutes / 60), static_cast<int>(minutes % 60));
    else snprintf(status, sizeof(status), "%s%s%d MIN", mark, uiText("NEXT RINGS IN ", "PROCHAIN DANS "), static_cast<int>(minutes));
    statusColour = minutes < 0 ? TFT_DARKGREY : *mark ? TFT_YELLOW : TFT_GREEN;
  }
  display.setTextColor(statusColour, TFT_BLACK); display.setCursor(6, 112);
  if (alarmColumn == AlarmColumn::Sound && !alarmOnAddRow() && !alarmTyped.active()) {
    const String &path = alarmSounds[alarmRow];
    display.print(uiText("SOUND: ", "SON: "));
    if (path.length()) printFont0Text(utf8Head(alarmSongTitle(path), frenchUi ? 33 : 31)); else display.print(uiText("BEEPS", "BIPS"));
  } else display.print(status);
  display.setTextColor(TFT_DARKGREY, TFT_BLACK); display.setCursor(6, 123);
  if (alarmOnAddRow()) display.print(uiText("ENTER OR 0-9: NEW ALARM", "ENTER OU 0-9: NOUVEAU"));
  else if (alarmTyped.active()) display.print(uiText("0-9 DIGIT  DEL UNDO  ENTER OK", "0-9 CHIFFRE  DEL ANNULE  ENTER OK"));
  else if (alarmColumn == AlarmColumn::Time) display.print(uiText("0-9 TIME  < > DAYS  DEL DELETE", "0-9 HEURE < > JOURS DEL EFFACER"));
  else if (alarmColumn == AlarmColumn::Sound) display.print(uiText("ENTER CHOOSE SONG  DEL DELETE", "ENTER CHOISIR    DEL EFFACER"));
  else display.print(uiText("ENTER ON/OFF  0-9 TIME  DEL DELETE", "ENTER OUI/NON 0-9 HEURE DEL EFFACER"));
}

void drawStopwatch() {
  auto &display = uiCanvas; display.fillScreen(TFT_BLACK); drawHeader(uiText("STOPWATCH", "CHRONO"));
  const uint32_t elapsed = stopwatch.elapsedMs(millis());
  char text[16];
  const unsigned seconds = elapsed / 1000;
  if (seconds >= 3600) snprintf(text, sizeof(text), "%u:%02u:%02u", seconds / 3600, seconds / 60 % 60, seconds % 60);
  else snprintf(text, sizeof(text), "%u:%02u.%u", seconds / 60, seconds % 60, static_cast<unsigned>(elapsed / 100 % 10));
  centerText(text, 40, 4, stopwatch.running ? TFT_GREEN : TFT_WHITE, TFT_BLACK);
  drawFooter(stopwatch.running ? uiText("KEEPS GOING IN OTHER APPS", "CONTINUE DANS LES AUTRES APPS") : "",
             stopwatch.running ? uiText("ENTER STOP         DEL RESET", "ENTER ARRET        DEL ZERO") : uiText("ENTER START        DEL RESET", "ENTER DEPART       DEL ZERO"));
}

// The big clock: 24-hour time across the screen, the date, and when the next alarm rings. There is always a
// time: an estimate says so under the date, and a time lost with the power is grey with one line asking for Wi-Fi.
const char *const kDayNames[2][7] = {{"SUNDAY", "MONDAY", "TUESDAY", "WEDNESDAY", "THURSDAY", "FRIDAY", "SATURDAY"},
                                     {"DIMANCHE", "LUNDI", "MARDI", "MERCREDI", "JEUDI", "VENDREDI", "SAMEDI"}};
const char *const kMonthNames[2][12] = {{"JAN", "FEB", "MAR", "APR", "MAY", "JUN", "JUL", "AUG", "SEP", "OCT", "NOV", "DEC"},
                                        {"JANV", "FEVR", "MARS", "AVR", "MAI", "JUIN", "JUIL", "AOUT", "SEPT", "OCT", "NOV", "DEC"}};

String font0Cp437Text(const String &text);
// Centred, with accents (É in ESTIMÉ): Font0 draws CP437, one byte a letter.
void centerFont0(const String &text, int y, uint8_t size, uint16_t colour, uint16_t background) { centerText(font0Cp437Text(text), y, size, colour, background); }

// One line on a day off or a ped day, for a device with a SCHOOL alarm: today's until its alarm time would have
// passed, then tomorrow's. Empty when there is nothing to say.
String schoolDayNote(const struct tm &now) {
  bool any = false;
  for (int row = 0; row < alarms.count; row++) any = any || (alarms.entries[row].weekdays && alarms.entries[row].school);
  if (!any || schoolDays.empty()) return "";
  const long today = wallDay(now);
  for (long day : {today, today + 1}) {
    if (day == today && now.tm_hour >= 12) continue;  // the afternoon looks at tomorrow
    const char letter = schoolDays.kind(day);
    if (letter != 'N' && letter != 'G') continue;
    const String reason = schoolReason(day);
    const String when = day == today ? uiText("TODAY", "AUJOURD'HUI") : uiText("TOMORROW", "DEMAIN");
    if (letter == 'N') return when + uiText(", NO SCHOOL: ", ", PAS D'ECOLE: ") + reason;
    return when + ": " + reason;
  }
  return "";
}

void drawIdleClock() {
  auto &display = uiCanvas; display.fillScreen(TFT_BLACK);
  struct tm now{};
  if (!wallClock(now)) { centerText("--:--", 6, 7, TFT_DARKGREY, TFT_BLACK); return; }
  const clocktrust::Tier tier = clockTier();
  const bool night = clockapps::isBedtime(now.tm_hour);
  char text[40];
  snprintf(text, sizeof(text), "%02d:%02d", now.tm_hour, now.tm_min);
  centerText(text, 6, 7, tier == clocktrust::Tier::Unknown ? TFT_DARKGREY : night ? TFT_ORANGE : TFT_WHITE, TFT_BLACK);
  const int language = frenchUi ? 1 : 0;
  if (tier == clocktrust::Tier::Unknown) {
    // The guess is behind by however long the device was off: no date, no alarm countdown by it.
    centerText(uiText("TIME UNKNOWN", "HEURE INCONNUE"), 70, 2, TFT_ORANGE, TFT_BLACK);
    centerText(uiText("CONNECT TO WI-FI", "CONNECTE LE WI-FI"), 94, 2, TFT_WHITE, TFT_BLACK);
    if (alarmMinutesUntil(now) >= 0)
      centerText(uiText("ALARMS RING ONCE IT IS SET", "LES REVEILS SONNERONT APRES"), 112, 1, TFT_DARKGREY, TFT_BLACK);
    return;
  }
  snprintf(text, sizeof(text), "%s %d %s", kDayNames[language][now.tm_wday], now.tm_mday, kMonthNames[language][now.tm_mon]);
  centerText(text, 70, 2, TFT_DARKGREY, TFT_BLACK);
  const bool estimated = tier == clocktrust::Tier::Estimated;
  if (estimated) centerFont0(uiText("ESTIMATED", "ESTIMÉ"), 86, 1, TFT_YELLOW, TFT_BLACK);
  int next = -1;
  const int32_t minutes = alarmMinutesUntil(now, &next);
  if (alarms.snoozed) {
    centerText(uiText("ALARM SNOOZED", "REVEIL REPORTE"), 94, 2, TFT_YELLOW, TFT_BLACK);
  } else if (minutes >= 0 && next >= 0) {
    // The time it will ring, which a SCHOOL alarm can move earlier, not the time it is set for.
    const int ringsAt = (now.tm_hour * 60 + now.tm_min + minutes) % 1440;
    snprintf(text, sizeof(text), "%s %s%02d:%02d", uiText("ALARM", "REVEIL"), estimated ? "~" : "", ringsAt / 60, ringsAt % 60);
    centerText(text, 94, 2, night ? TFT_DARKGREEN : TFT_GREEN, TFT_BLACK);
    // Within a day, how long; within a week, which day; further off (a school break), the date.
    const int daysAhead = (now.tm_hour * 60 + now.tm_min + minutes) / 1440;
    if (daysAhead >= 7) {
      struct tm on = now; on.tm_mday += daysAhead; on.tm_isdst = -1; mktime(&on);
      snprintf(text, sizeof(text), "%s %d %s", kDayNames[language][on.tm_wday], on.tm_mday, kMonthNames[language][on.tm_mon]);
    } else if (minutes >= 1440) snprintf(text, sizeof(text), "%s", kDayNames[language][(now.tm_wday + daysAhead) % 7]);
    else if (minutes >= 60) snprintf(text, sizeof(text), "%s%d H %02d MIN", uiText("IN ", "DANS "), static_cast<int>(minutes / 60), static_cast<int>(minutes % 60));
    else snprintf(text, sizeof(text), "%s%d MIN", uiText("IN ", "DANS "), static_cast<int>(minutes));
    centerText(text, 112, 1, TFT_DARKGREY, TFT_BLACK);
  } else {
    centerText(uiText("NO ALARM ON", "AUCUN REVEIL ACTIF"), 100, 1, TFT_DARKGREY, TFT_BLACK);
  }
  // Smart alarms: why a SCHOOL alarm is quiet, today or tomorrow (the evening before), in the parent's words.
  const String why = sleepTimer.on ? String() : schoolDayNote(now);
  // A line too long is cut with ~, never shrunk (AGENDA has it whole).
  if (why.length()) centerFont0(utf8Head(why, 39) == why ? why : utf8Head(why, 38) + "~", 123, 1, TFT_CYAN, TFT_BLACK);
  if (sleepTimer.on) {
    snprintf(text, sizeof(text), "%s%s", uiText("SLEEP ", "DODO "), clockText(sleepTimer.leftSeconds(millis())).c_str());
    centerText(text, 123, 1, TFT_CYAN, TFT_BLACK);
  }
}

// It takes over from any screen but the walkie, the hunt and charging, once the clock is set.
bool idleClockAllowed() {
  if (ringingNow() != Ringing::None || voiceRecording || spacePttHeld) return false;
  if (screenMode == ScreenMode::Remote && remoteOpen && remoteCar.connected(millis())) return false;  // a car is being driven
  return screenMode != ScreenMode::Walkie && screenMode != ScreenMode::VoiceMessages && screenMode != ScreenMode::FoxFinding &&
         screenMode != ScreenMode::Charging && screenMode != ScreenMode::ChargingConfirm;
}

void setIdleClock(bool shown) {
  if (idleClockShown == shown) return;
  idleClockShown = shown; renderDirty = true;
  if (shown) brightnessBeforeIdle = M5Cardputer.Display.getBrightness();
  else M5Cardputer.Display.setBrightness(brightnessBeforeIdle);
  Serial.printf("IDLE clock %s\n", shown ? "shown" : "hidden");
}

// ---- Sleep ----
// Left open on the idle clock, a Cardputer ran from full to empty overnight (Jay, 2026-11-22): the clock kept
// Wi-Fi connected, the CPU at full speed and the backlight on. After a while on the idle clock it sleeps for
// real: screen and backlight off, radio off, the chip in light sleep. Any key (the keyboard chip's interrupt
// line, GPIO11) or the rear button (GPIO0) wakes it, and that key does nothing else. Otherwise it wakes only
// when something is due: a running timer's or a snooze's end, or an alarm's minute (sleepWakeInMs). Messages are
// fetched when it wakes. It never sleeps while something plays, rings, records, charges or syncs, or while a
// screen-time session counts down.
constexpr uint32_t kSleepAfterMs = 10 * 60000u;   // without a key; the idle clock comes at 2 minutes
constexpr gpio_num_t kKeyboardInterruptPin = GPIO_NUM_11;
constexpr gpio_num_t kRearButtonPin = GPIO_NUM_0;
bool sleeping = false;

bool sleepAllowed() {
  return idleClockShown && idleClockAllowed() && !media::active() && !mediaStarting && !mediaTasksWanted &&
         !chargingModeActive && !library::cardSyncRunning() && !walkieConnected && alarmSong == AlarmSong::None &&
         !messageNotificationActive && !messageNotificationPending && !audioPlaying &&
         // A screen-time session counting down: someone may be using it without keys, and its warnings must show.
         screenTime.countdown.state != clockapps::Countdown::State::Running;
}

void radioOffForSleep();
void enterSleep() {
  sleeping = true;
  markClockNow();  // The chip keeps counting asleep; if the battery runs out, this is the last time known.
  Serial.println("SLEEP entered");
  radioOffForSleep();
  M5Cardputer.Speaker.end();
  M5Cardputer.Display.setBrightness(0);
  M5Cardputer.Display.sleep();
}

void leaveSleep(const char *why) {
  sleeping = false;
  alarmCheckAsking = false;  // a key or a ring ends the pre-alarm check too
  M5Cardputer.Display.wakeup();
  setIdleClock(false);  // gives the backlight back
  M5Cardputer.Speaker.begin(); applyVolumes();
  sleepRadioOff = false; syncOverride = true;
  lastUserInputAt = millis(); inputQuarantined = true;  // the waking key does nothing else
  renderDirty = true;
  Serial.printf("SLEEP left: %s\n", why);
}

// The pre-alarm clock check (v0.67). Asleep, the chip keeps time on its internal oscillator (the ADV has no
// 32 kHz crystal), and Albie's 07:00 alarm rang at 06:30 (2026-11-25; cause unproven, the sleep clock is
// the likely one). So a sleeping device with a saved Wi-Fi wakes kAlarmCheckAheadMs before an alarm by its
// own clock, asks the time servers, and rings by the corrected clock: woken again before the alarm if the
// correction moved it further away, kept awake (on the main crystal) once it is near, and ringing at once if
// the alarm's minute has already passed. No answer within kAlarmCheckWaitMs: it rings by the chip's clock,
// as before.
constexpr uint32_t kAlarmCheckAheadMs = 5 * 60000u;
constexpr uint32_t kAlarmCheckWaitMs = 2 * 60000u;
constexpr int64_t kAlarmCatchUpS = 30 * 60;   // an alarm missed by a slow clock rings late, up to this late
uint32_t alarmCheckStartedAt = 0;
uint32_t alarmCheckSyncCount = 0;  // clockSyncCount when the check started: a change is the answer
int64_t alarmCheckTargetS = 0;     // the alarm's minute (UTC seconds) the check is for
int64_t alarmAnsweredTargetS = 0;  // the last alarm a check got an answer for
int64_t alarmFailedTargetS = 0;    // the last alarm a check got no answer for: it rings by the chip's clock
// The nightly check (Jay, 2026-11-25): at 05:00 by the device's own clock, asleep or awake, it asks the time
// servers once, so the morning starts from a corrected clock. A check with alarmCheckTargetS 0 is this one.
constexpr int kNightCheckHour = 5;
int nightCheckDoneYday = -1;       // the day (chip's clock) the nightly check last ran, answered or not
int nightCheckYday = -1;           // the day of the one running
bool nightAwakeAsking = false;     // awake at 05:00: the same ask through the running network task
bool nightAwakeHadOverride = false;

bool alarmCheckPossible() {
  return !localOnlyMode && !wifiProfiles.empty() && !chargingModeActive;
}

bool nightCheckDue(int *yearDay = nullptr) {
  struct tm wall{};
  if (!alarmCheckPossible() || !getLocalTime(&wall, 10) || wall.tm_hour != kNightCheckHour || wall.tm_yday == nightCheckDoneYday) return false;
  if (yearDay) *yearDay = wall.tm_yday;
  return true;
}

// The next alarm's minute in UTC seconds by the chip's clock, or 0 if none will ring (or the clock can't ring).
int64_t nextAlarmAtS() {
  struct tm wall{};
  if (!alarmClock(wall)) return 0;
  const int32_t minutes = alarmMinutesUntil(wall);
  if (minutes <= 0) return 0;
  return clockNowS() - wall.tm_sec + static_cast<int64_t>(minutes) * 60;
}

// Milliseconds until something must wake the device: a running timer's end, a snooze's end, the start of the
// next alarm's minute, or the pre-alarm check before it. No radio while asleep. UINT32_MAX when nothing is
// due: only a key wakes it then.
uint32_t sleepWakeInMs() {
  const uint32_t now = millis();
  uint32_t wake = UINT32_MAX;
  if (timerCountdown.state == clockapps::Countdown::State::Running) wake = std::min(wake, std::max<uint32_t>(timerCountdown.leftMs(now), 1));
  if (alarms.snoozed) wake = std::min(wake, clockapps::reached(now, alarms.snoozeUntil) ? 1u : alarms.snoozeUntil - now);
  const int64_t alarmAt = nextAlarmAtS();
  if (alarmAt > 0) {
    // Half a second into the alarm's minute, so the minute check sees it at once.
    int64_t untilRing = (alarmAt - clockNowS()) * 1000 + 500;
    // Far enough off for a check first: wake that much early (the check itself decides what's next).
    if (alarmCheckPossible() && untilRing > static_cast<int64_t>(kAlarmCheckAheadMs) + 30000) untilRing -= kAlarmCheckAheadMs;
    wake = std::min<uint32_t>(wake, static_cast<uint32_t>(std::max<int64_t>(1, std::min<int64_t>(untilRing, UINT32_MAX - 1))));
  }
  // The next 05:00 by the chip's clock, for the nightly check (today's if it hasn't run yet).
  struct tm wall{};
  if (alarmCheckPossible() && getLocalTime(&wall, 10)) {
    const int32_t secondOfDay = wall.tm_hour * 3600 + wall.tm_min * 60 + wall.tm_sec;
    const int32_t at = kNightCheckHour * 3600;
    // Today's, unless it has run today or 05:00 has gone by; then tomorrow's.
    const bool todayPending = wall.tm_yday != nightCheckDoneYday && wall.tm_hour <= kNightCheckHour;
    int32_t until = at - secondOfDay;
    if (!todayPending) until += 86400;
    wake = std::min<uint32_t>(wake, static_cast<uint32_t>(std::max<int32_t>(until, 0)) * 1000u + 500u);
  }
  return wake;
}

// One light sleep: until a key, the rear button, or the wake time. True if a key or the button woke it.
bool sleepOnce(uint32_t forMs) {
  if (forMs != UINT32_MAX) esp_sleep_enable_timer_wakeup(static_cast<uint64_t>(forMs) * 1000);
  else esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);
  gpio_wakeup_enable(kKeyboardInterruptPin, GPIO_INTR_LOW_LEVEL);
  gpio_wakeup_enable(kRearButtonPin, GPIO_INTR_LOW_LEVEL);
  esp_sleep_enable_gpio_wakeup();
  const int64_t before = clockNowUs();
  esp_light_sleep_start();
  const int64_t slept = clockNowUs() - before;
  if (slept > 0) asleepUsSinceSync += static_cast<uint64_t>(slept);
  const bool byKey = esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_GPIO;
  gpio_wakeup_disable(kKeyboardInterruptPin);
  gpio_wakeup_disable(kRearButtonPin);
  // The keyboard reader's interrupt on GPIO11 is on both edges; the wake setting replaced that with low level.
  gpio_set_intr_type(kKeyboardInterruptPin, GPIO_INTR_ANYEDGE);
  return byKey;
}

void serviceClockApps();
void serviceClockTrust();
void startRinging();

void radioOffForSleep() {
  sleepRadioOff = true;
  for (const uint32_t started = millis(); !radioIsOff && millis() - started < 5000;) delay(20);
}

// Asleep, an alarm within kAlarmCheckAheadMs: start the check, or keep it going. True while the device must
// stay awake (radio on and waiting, or near the alarm on a corrected clock).
bool serviceAlarmCheck() {
  const int64_t alarmAt = nextAlarmAtS();
  const int64_t nearMs = static_cast<int64_t>(kAlarmCheckAheadMs) + 30000;
  if (alarmCheckAsking) {
    if (clockSyncCount != alarmCheckSyncCount && alarmCheckTargetS == 0) {
      alarmCheckAsking = false; syncOverride = false; nightCheckDoneYday = nightCheckYday;
      Serial.println("CLOCK nightly check answered");
      radioOffForSleep();
      return serviceAlarmCheck();
    }
    if (clockSyncCount != alarmCheckSyncCount) {
      alarmCheckAsking = false; syncOverride = false;
      const int64_t nowS = clockNowS();
      alarmAnsweredTargetS = alarmCheckTargetS;
      Serial.printf("ALARM check answered; alarm in %lld s by the corrected clock\n", static_cast<long long>(alarmCheckTargetS - nowS));
      // A clock that ran slow: the alarm's minute already went by. Ring it now, if it isn't long past.
      if (nowS >= alarmCheckTargetS && nowS - alarmCheckTargetS < kAlarmCatchUpS) {
        struct tm target{}; const time_t at = static_cast<time_t>(alarmCheckTargetS);
        localtime_r(&at, &target);
        if (alarmsDue(target)) {
          Serial.println("ALARM check: the corrected clock is past the alarm; ringing now");
          alarmRinging = true; startRinging();
        }
      }
      radioOffForSleep();
      // Decided below on the corrected clock, after the radio is off: near the alarm, it stays awake.
      return serviceAlarmCheck();
    }
    // No answer in time, or the chip's clock reached the alarm first: ring by the chip's clock, as before.
    if (millis() - alarmCheckStartedAt >= kAlarmCheckWaitMs || (alarmCheckTargetS && alarmAt != alarmCheckTargetS)) {
      alarmCheckAsking = false; syncOverride = false; clockCheckWhy = "sync";
      if (alarmCheckTargetS) { alarmFailedTargetS = alarmCheckTargetS; Serial.println("ALARM check: no time server answered; ringing by the chip's clock"); }
      else { nightCheckDoneYday = nightCheckYday; Serial.println("CLOCK nightly check: no time server answered"); }
      radioOffForSleep();
      return false;
    }
    return true;
  }
  // Answered on this approach with no light sleep since: awake on the main crystal for the last few minutes,
  // through the alarm's whole minute (the minute check runs once a second). A sleep since the answer drifted
  // again, so that asks again.
  const int64_t nowS = clockNowS();
  if (alarmAnsweredTargetS && asleepUsSinceSync == 0 && nowS < alarmAnsweredTargetS + 60 &&
      (alarmAnsweredTargetS - nowS) * 1000 <= nearMs) return true;
  int yearDay = -1;
  if (nightCheckDue(&yearDay)) {
    alarmCheckTargetS = 0; nightCheckYday = yearDay; alarmCheckStartedAt = millis(); alarmCheckSyncCount = clockSyncCount;
    alarmCheckAsking = true;
    syncOverride = true; clockAskWanted = true; sleepRadioOff = false;
    clockCheckWhy = "night-check";
    Serial.println("CLOCK nightly check: asking the time servers");
    return true;
  }
  if (alarmAt == 0 || (alarmAt - nowS) * 1000 > nearMs) return false;
  if (alarmFailedTargetS == alarmAt || !alarmCheckPossible()) return false;
  // A check for this approach: the first, or another after one that moved the alarm further away.
  alarmCheckTargetS = alarmAt; alarmCheckStartedAt = millis(); alarmCheckSyncCount = clockSyncCount;
  alarmCheckAsking = true; clockCheckWhy = "alarm-check";
  syncOverride = true; clockAskWanted = true; sleepRadioOff = false;  // past the night-time Wi-Fi rule too
  Serial.printf("ALARM check: alarm in %lld s by the chip's clock; asking the time servers\n", static_cast<long long>(alarmAt - clockNowS()));
  return true;
}

void serviceClockApps();

// Called first in each loop: true while asleep (the loop does nothing else then).
bool serviceSleep() {
  if (!sleeping) {
    if (sleepAllowed() && millis() - lastUserInputAt >= kSleepAfterMs) enterSleep();
    return sleeping;
  }
  // The alarm's minute first: past it, the next alarm is tomorrow's and the check below would sleep through it.
  serviceClockApps();
  // The pre-alarm check keeps the chip awake (radio on, or on the main crystal near the alarm), screen off.
  const bool awake = ringingNow() == Ringing::None && serviceAlarmCheck();
  bool byKey = false;
  if (ringingNow() != Ringing::None) {}
  else if (awake) { serviceClockTrust(); delay(50); }
  else byKey = sleepOnce(sleepWakeInMs());
  M5Cardputer.update();
  if (byKey || M5Cardputer.Keyboard.isPressed() || M5Cardputer.BtnA.isPressed()) { leaveSleep("key"); return false; }
  serviceClockApps();
  if (ringingNow() != Ringing::None) { leaveSleep("ringing"); return false; }
  return true;
}

// Awake at 05:00 (not asleep, not charging): the nightly check through the running network task, past the
// night-time Wi-Fi rule for at most kAlarmCheckWaitMs.
void serviceNightCheckAwake() {
  if (sleeping) return;
  if (nightAwakeAsking) {
    if (clockSyncCount != alarmCheckSyncCount || millis() - alarmCheckStartedAt >= kAlarmCheckWaitMs) {
      Serial.println(clockSyncCount != alarmCheckSyncCount ? "CLOCK nightly check answered" : "CLOCK nightly check: no time server answered");
      nightAwakeAsking = false; nightCheckDoneYday = nightCheckYday; syncOverride = nightAwakeHadOverride; clockCheckWhy = "sync";
    }
    return;
  }
  int yearDay = -1;
  if (alarmCheckAsking || !nightCheckDue(&yearDay)) return;
  nightCheckYday = yearDay; alarmCheckStartedAt = millis(); alarmCheckSyncCount = clockSyncCount;
  nightAwakeAsking = true; nightAwakeHadOverride = syncOverride;
  syncOverride = true; clockAskWanted = true; clockCheckWhy = "night-check";
  Serial.println("CLOCK nightly check: asking the time servers");
}

void serviceIdleClock() {
  const uint32_t now = millis();
  if (!idleClockShown) {
    if (now - lastUserInputAt >= clockapps::kIdleClockMs && idleClockAllowed()) setIdleClock(true);
    return;
  }
  if (!idleClockAllowed()) { setIdleClock(false); return; }
  // At bedtime it dims to the charging screen's level.
  struct tm wall{};
  const uint8_t brightness = wallClock(wall) && clockapps::isBedtime(wall.tm_hour) ? std::min(kChargeBrightness, brightnessBeforeIdle) : brightnessBeforeIdle;
  if (M5Cardputer.Display.getBrightness() != brightness) M5Cardputer.Display.setBrightness(brightness);
  if (now - lastRenderAt >= 1000) renderDirty = true;
}

// The alert: the screen flashes, and the tone repeats until a key or the rear button stops it.
void drawRinging() {
  auto &display = uiCanvas;
  const bool flash = (millis() - ringStartedAt) / 500 % 2 == 0;
  const uint16_t background = flash ? TFT_RED : TFT_BLACK;
  const uint16_t colour = flash ? TFT_WHITE : TFT_YELLOW;
  display.fillScreen(background);
  const Ringing what = ringingNow();
  if (what == Ringing::Alarm) {
    centerText(uiText("ALARM", "REVEIL"), 8, 3, colour, background);
    centerText(String(clockTier() == clocktrust::Tier::Estimated ? "~" : "") + ringingAlarmText(), 40, 4, colour, background);
    centerText(uiText("ENTER = STOP", "ENTER = ARRET"), 86, 2, colour, background);
    centerText(uiText("OTHER KEY: SNOOZE", "AUTRE: DANS 5 MIN"), 108, 2, colour, background);
    return;
  }
  centerText(uiText("TIME'S UP!", "C'EST FINI !"), 14, 3, colour, background);
  if (what == Ringing::ScreenTime) centerText(uiText("SCREEN TIME IS OVER", "TEMPS D'ECRAN FINI"), 54, 2, colour, background);
  else centerText(String(uiText("TIMER ", "MINUTEUR ")) + clockText(timerCountdown.durationMs / 1000), 54, 2, colour, background);
  centerText(uiText("ANY KEY = STOP", "UNE TOUCHE = ARRET"), 100, 2, colour, background);
}

struct RingNote { uint16_t frequency; uint16_t ms; uint16_t gapMs; };
// Three different calls, so a kid can tell them apart from the next room.
constexpr RingNote kAlarmRing[] = {{1760, 140, 60}, {1319, 140, 60}, {1760, 140, 60}, {1319, 140, 600}};
constexpr RingNote kTimerRing[] = {{2093, 120, 90}, {2093, 120, 90}, {2093, 120, 700}};
constexpr RingNote kScreenRing[] = {{1568, 180, 40}, {1319, 180, 40}, {1047, 300, 700}};

void startRinging() {
  const uint32_t now = millis();
  // Charging mode has the speaker off and the screen dim; an alert brings the device back.
  if (chargingModeActive) exitChargingMode();
  stopMorningAudio();  // A snooze ringing again ends the overview's sound.
  if (media::active() && alarmSong == AlarmSong::None) stopMediaNow();
  if (audioPlaying) stopVoicePlayback();
  sleepTimer.cancel();
  messageNotificationPending = false; messageNotificationActive = false;
  ringStartedAt = now; ringKeysFrom = now + 1000; nextRingToneAt = now; ringStep = 0;
  if (ringingNow() == Ringing::Alarm && alarmSong == AlarmSong::None && alarms.ringing >= 0 && alarms.ringing < alarms.count &&
      alarmSounds[alarms.ringing].length() && sdReady) beginAlarmSong();
  renderDirty = true;
  Serial.printf("CLOCK ringing %d\n", static_cast<int>(ringingNow()));
}

void dismissRinging(bool stop) {
  const Ringing what = ringingNow();
  const int alarmHour = what == Ringing::Alarm && alarms.ringing >= 0 && alarms.ringing < alarms.count ? alarms.entries[alarms.ringing].hour : -1;
  if (what == Ringing::Alarm) { alarmRinging = false; if (!stop) alarms.snooze(millis()); stopAlarmSong(); }
  else if (what == Ringing::ScreenTime) screenTime.countdown.reset();
  else if (what == Ringing::Timer) timerCountdown.reset();
  M5Cardputer.Speaker.stop(0);
  if (ringingNow() != Ringing::None) startRinging();
  Serial.printf("CLOCK dismissed %d %s\n", static_cast<int>(what), stop ? "stop" : "snooze");
  // A morning alarm's first snooze or stop of the day opens the Morning Overview.
  if (alarmHour >= 0 && ringingNow() == Ringing::None) morningAfterAlarm(static_cast<uint8_t>(alarmHour));
  renderDirty = true;
}

// Louder over time: from the alarm volume (LOW at least) up a step every 10 s, to full in 30 seconds.
void serviceRingTone(uint32_t now) {
  const Ringing what = ringingNow();
  if (what == Ringing::None || !clockapps::reached(now, nextRingToneAt)) return;
  const uint8_t ramp = std::min<uint32_t>(4, std::max<uint8_t>(alarmLevel, kAlarmFloorLevel) + (now - ringStartedAt) / 10000);
  if (what == Ringing::Alarm && alarmSong == AlarmSong::Playing && (alarmSongHeard || media::state() == media::State::Playing)) {
    // The song rings instead of the beeps, getting louder the same way.
    applyMediaVolume(kVolumeValues[ramp]);
    nextRingToneAt = now + 250; return;
  }
  const RingNote *notes = what == Ringing::Alarm ? kAlarmRing : what == Ringing::Timer ? kTimerRing : kScreenRing;
  const uint8_t count = what == Ringing::Alarm ? 4 : 3;
  const RingNote note = notes[ringStep % count];
  ringStep++;
  nextRingToneAt = now + note.ms + note.gapMs;
  messageNotificationPending = false; messageNotificationActive = false;
  if (voiceRecording) return;  // The microphone has the codec; the screen still flashes.
  applyToneVolume(kVolumeValues[ramp]);
  M5Cardputer.Speaker.tone(note.frequency, note.ms, 0, true);
  lastToneAt = now;
}

void serviceClockApps() {
  const uint32_t now = millis();
  static bool clockReported = false;
  if (clockFromNtp && !clockReported) {
    clockReported = true; struct tm wall{};
    if (getLocalTime(&wall, 10)) Serial.printf("CLOCK set by NTP %04d-%02d-%02d %02d:%02d:%02d\n", wall.tm_year + 1900, wall.tm_mon + 1, wall.tm_mday, wall.tm_hour, wall.tm_min, wall.tm_sec);
  }
  bool ring = timerCountdown.expire(now);
  const clockapps::Warning warning = screenTime.warning(now);
  if (screenTime.countdown.expire(now)) ring = true;
  if (alarms.snoozeDue(now)) { alarmRinging = true; ring = true; }
  if (now - lastAlarmCheckAt >= 1000) {
    lastAlarmCheckAt = now;
    struct tm wall{};
    if (alarmClock(wall) && alarmsDue(wall)) { alarmRinging = true; ring = true; }
  }
  if (ring) startRinging();
  if (warning != clockapps::Warning::None && !ring) {
    Serial.printf("CLOCK warning %s\n", warning == clockapps::Warning::OneMinute ? "1 min" : "5 min");
    if (!chargingModeActive) {
      bannerWarning = warning; bannerUntil = now + 10000; renderDirty = true;
      if (!voiceRecording) {
        // A warning is a system sound, at the middle step at least, as before v0.67: it must be heard.
        applyToneVolume(kVolumeValues[std::max<uint8_t>(systemLevel, 2)]);
        M5Cardputer.Speaker.tone(1319, 150, 0, true); M5Cardputer.Speaker.tone(1760, 250, 0, false);
        lastToneAt = now;
      }
    }
  }
  if (bannerWarning != clockapps::Warning::None && clockapps::reached(now, bannerUntil)) { bannerWarning = clockapps::Warning::None; renderDirty = true; }
  serviceRingTone(now);
  // Redraws: the flash, the counting screens, and HOME's line while something counts.
  const uint32_t since = now - lastRenderAt;
  if (ringingNow() != Ringing::None) { if (since >= 250) renderDirty = true; return; }
  if (screenMode == ScreenMode::Stopwatch && stopwatch.running && since >= 100) renderDirty = true;
  else if ((screenMode == ScreenMode::Timer || screenMode == ScreenMode::ScreenTime) && since >= 250) renderDirty = true;
  else if (screenMode == ScreenMode::Alarm && (since >= 1000 || (alarmBumpAt && millis() - alarmBumpAt < kHomeBumpMs + 100 && since >= 50))) renderDirty = true;
  else if (screenMode == ScreenMode::Home && clockLine().length() && since >= 1000) renderDirty = true;
}

constexpr uint16_t kTimerPresetMinutes[] = {1, 2, 3, 5, 10, 15, 20, 30, 45, 60};
constexpr uint16_t kScreenTimeMinutes[] = {15, 30, 45, 60, 90, 120};

void editAlarm(int row, uint8_t hour, uint8_t minute) {
  clockapps::AlarmEntry &entry = alarms.entries[row];
  entry.hour = hour; entry.minute = minute;
  if (alarms.ringing == row) alarms.snoozed = false;
  // Setting the time to the minute it is now doesn't ring at once.
  struct tm wall{};
  if (wallClock(wall)) entry.lastFired = clockapps::Alarms::minuteKey(wall.tm_yday, wall.tm_hour, wall.tm_min);
  saveClockSettings();
}

// A key that can't act here: a falling tone and the cursor turns red for a moment.
void bumpAlarm() { alarmBumpAt = millis(); if (!alarmBumpAt) alarmBumpAt = 1; playDeniedTone(); }

// The time being typed goes into the alarm if it makes one. False, with a bump, if it doesn't, so
// the cursor stays on it: Del takes back digits.
bool commitAlarmTyping() {
  if (!alarmTyped.active()) return true;
  if (!alarmTyped.valid()) { bumpAlarm(); return false; }
  editAlarm(alarmRow, alarmTyped.hour(), alarmTyped.minute());
  alarmTyped.clear();
  return true;
}

// The alarm list's keys. False when the key did nothing, so no key tone plays over the bump.
bool handleAlarmKeys(const Keyboard_Class::KeysState &keys, int digit, bool goUp, bool goDown, bool goLeft, bool goRight) {
  if (goUp || goDown) {
    const int target = alarmRow + (goDown ? 1 : -1);
    if (target < 0 || target >= alarmRowCount()) { bumpAlarm(); return false; }
    if (!commitAlarmTyping()) return false;
    alarmRow = static_cast<uint8_t>(target);
    return true;
  }
  if (alarmOnAddRow()) {
    if (!keys.enter && digit < 0) { bumpAlarm(); return false; }
    if (!alarms.add()) { bumpAlarm(); return false; }
    alarmRow = alarms.count - 1; alarmColumn = AlarmColumn::Time; alarmTyped.clear(); alarmSounds[alarmRow] = "";
    editAlarm(alarmRow, alarms.entries[alarmRow].hour, alarms.entries[alarmRow].minute);
    if (digit >= 0 && !alarmTyped.accept(digit)) bumpAlarm();
    return true;
  }
  clockapps::AlarmEntry &entry = alarms.entries[alarmRow];
  if (goLeft || goRight) {
    const int target = static_cast<int>(alarmColumn) + (goRight ? 1 : -1);
    if (target < 0 || target > static_cast<int>(AlarmColumn::Sound)) { bumpAlarm(); return false; }
    if (!commitAlarmTyping()) return false;
    alarmColumn = static_cast<AlarmColumn>(target);
    return true;
  }
  if (keys.del) {
    // While typing, Del takes back one digit; otherwise it deletes the alarm.
    if (alarmTyped.undo()) return true;
    alarms.remove(alarmRow); alarmColumn = AlarmColumn::Time;
    for (int index = alarmRow; index + 1 < clockapps::kMaxAlarms; index++) alarmSounds[index] = alarmSounds[index + 1];
    alarmSounds[clockapps::kMaxAlarms - 1] = "";
    saveClockSettings();
    return true;
  }
  if (digit >= 0) {
    // A digit on a switch types the time too.
    alarmColumn = AlarmColumn::Time;
    if (!alarmTyped.accept(digit)) { bumpAlarm(); return false; }
    if (alarmTyped.full()) {
      if (!alarmTyped.valid()) { bumpAlarm(); return false; }
      commitAlarmTyping();
    }
    return true;
  }
  if (keys.enter) {
    // On the time, Enter takes what is typed, or steps to the first switch; on a switch, it flips it.
    if (alarmColumn == AlarmColumn::Time) {
      if (alarmTyped.active()) return commitAlarmTyping();
      alarmColumn = AlarmColumn::Weekdays; return true;
    }
    if (alarmColumn == AlarmColumn::Sound) { openAlarmSoundPicker(); return true; }
    // The weekday switch steps off, MON-FRI, SCHOOL (by the kid's school days), off.
    if (alarmColumn == AlarmColumn::Weekdays) {
      if (!entry.weekdays) { entry.weekdays = true; entry.school = false; }
      else if (!entry.school) entry.school = true;
      else { entry.weekdays = false; entry.school = false; }
    } else entry.weekends = !entry.weekends;
    if (alarms.ringing == alarmRow && !entry.on()) alarms.snoozed = false;
    editAlarm(alarmRow, entry.hour, entry.minute);
    return true;
  }
  bumpAlarm();
  return false;
}

bool handleClockKeys(const Keyboard_Class::KeysState &keys, bool goUp, bool goDown, bool goLeft, bool goRight) {
  const uint32_t now = millis();
  using State = clockapps::Countdown::State;
  int digit = -1;
  for (const auto character : keys.word) if (character >= '0' && character <= '9') digit = character - '0';
  if (screenMode == ScreenMode::Timer) {
    const State state = timerCountdown.state;
    if (keys.enter) {
      if (state == State::Running) timerCountdown.pause(now);
      else if (timerCountdown.start(now)) saveClockSettings();
      timerTyped = 0;
    } else if (keys.del) {
      if (state == State::Idle) timerCountdown.set(0);
      else timerCountdown.reset();
      timerTyped = 0;
    } else if (state != State::Idle) return true;
    else if (digit >= 0) { timerTyped = clockapps::timerPushDigit(timerTyped, digit); timerCountdown.set(clockapps::timerDigitsMs(timerTyped)); }
    else if (goUp || goDown) {
      const uint32_t minute = 60000, most = (99 * 60 + 59) * 1000u;
      const uint32_t current = timerCountdown.durationMs;
      timerCountdown.set(goUp ? std::min(most, current + minute) : current > minute ? current - minute : 0);
      timerTyped = 0;
    } else if (goLeft || goRight) {
      const uint32_t current = timerCountdown.durationMs;
      uint32_t next = current;
      if (goRight) { for (const uint16_t preset : kTimerPresetMinutes) if (preset * 60000u > current) { next = preset * 60000u; break; } }
      else { for (const uint16_t preset : kTimerPresetMinutes) if (preset * 60000u < current) next = preset * 60000u; }
      timerCountdown.set(next); timerTyped = 0;
    }
    return true;
  }
  if (screenMode == ScreenMode::ScreenTime) {
    clockapps::Countdown &countdown = screenTime.countdown;
    if (keys.enter) {
      if (countdown.state == State::Running) countdown.pause(now);
      else if (screenTime.start(now)) saveClockSettings();
    } else if (keys.del) countdown.reset();
    else if (countdown.state == State::Idle && (goUp || goDown || goLeft || goRight)) {
      const int count = sizeof(kScreenTimeMinutes) / sizeof(kScreenTimeMinutes[0]);
      int index = 0;
      for (int choice = 0; choice < count; choice++) if (kScreenTimeMinutes[choice] * 60000u == countdown.durationMs) index = choice;
      index = (index + ((goUp || goRight) ? 1 : count - 1)) % count;
      countdown.set(kScreenTimeMinutes[index] * 60000u);
    }
    return true;
  }
  if (screenMode == ScreenMode::Alarm) return handleAlarmKeys(keys, digit, goUp, goDown, goLeft, goRight);
  // Stopwatch.
  if (keys.enter) stopwatch.toggle(now);
  else if (keys.del) stopwatch.reset();
  return true;
}

void drawLanguage();
void drawChangelog();
void drawKeyHelp();
void render() {
  if (ringingNow() != Ringing::None) drawRinging();
  else if (idleClockShown) drawIdleClock();
  else if (screenMode == ScreenMode::Timer) drawTimer(); else if (screenMode == ScreenMode::Alarm) drawAlarm();
  else if (screenMode == ScreenMode::ScreenTime) drawScreenTime(); else if (screenMode == ScreenMode::Stopwatch) drawStopwatch();
  else if (screenMode == ScreenMode::Morning) drawMorning(); else if (screenMode == ScreenMode::Agenda) drawAgenda();
  else if (screenMode == ScreenMode::Chat) drawChat(); else if (screenMode == ScreenMode::Menu) drawMenu(); else if (screenMode == ScreenMode::Rooms) drawRooms();
  else if (screenMode == ScreenMode::Volume) drawVolume(); else if (screenMode == ScreenMode::Brightness) drawBrightness();
  else if (screenMode == ScreenMode::Places) drawPlaces(); else if (screenMode == ScreenMode::PlacePick) drawPlacePick(); else if (screenMode == ScreenMode::PlaceName) drawPlaceName(); else if (screenMode == ScreenMode::Language) drawLanguage(); else if (screenMode == ScreenMode::Changelog) drawChangelog();
  else if (screenMode == ScreenMode::EmojiRecipes) drawEmojiRecipes();
  else if (screenMode == ScreenMode::KeyHelp) drawKeyHelp();
  else if (screenMode == ScreenMode::VoiceMessages || screenMode == ScreenMode::Walkie) drawWalkie();
  else if (screenMode == ScreenMode::Status) drawStatus();
  else if (screenMode == ScreenMode::NetworkPassword) drawNetworkPassword();
  else if (screenMode == ScreenMode::ChargingConfirm) drawChargingConfirm();
  else if (screenMode == ScreenMode::Charging) drawCharging();
  else if (screenMode == ScreenMode::FoxFinding) drawFoxFinding();
  else if (screenMode == ScreenMode::Home) drawHome();
  else if (screenMode == ScreenMode::Library) drawLibrary();
  else if (screenMode == ScreenMode::LibrarySearch) drawLibrarySearch();
  else if (screenMode == ScreenMode::NowPlaying) drawNowPlaying();
  else if (screenMode == ScreenMode::Remote) drawRemote();
  else if (screenMode == ScreenMode::System) drawSystem();
  else drawNetworks();
  if (ringingNow() == Ringing::None) drawWarningBanner();
  if (uiCanvasReady) uiCanvas.pushSprite(0, 0);
  renderDirty = false; lastRenderAt = millis();
}

bool containsKey(const Keyboard_Class::KeysState &keys, char wanted) {
  return std::find(keys.word.begin(), keys.word.end(), wanted) != keys.word.end();
}

bool physicalKeyAt(uint8_t column, uint8_t row) {
  for (const auto &key : M5Cardputer.Keyboard.keyList()) {
    if (key.x == column && key.y == row) return true;
  }
  return false;
}

bool navUp() { return physicalKeyAt(11, 2); }
bool navLeft() { return physicalKeyAt(10, 3); }
bool navDown() { return physicalKeyAt(11, 3); }
bool navRight() { return physicalKeyAt(12, 3); }

// R/C, every loop: open and close the controller with the screen, feed it the car's packets, send what it
// says with the keys held now. Leaving sends one DRIVE of zeros, so the car stops at once.
void serviceRemote() {
  static const uint8_t broadcast[] = {0xff,0xff,0xff,0xff,0xff,0xff};
  uint8_t out[sizeof(CarMsgHorn) + sizeof(CarMsgDrive)];
  const uint32_t now = millis();
  const bool wanted = screenMode == ScreenMode::Remote && !sleeping;
  if (!wanted) {
    if (remoteOpen) {
      const size_t length = remoteCar.stop(out, sizeof out);
      if (length && espNowActive) esp_now_send(broadcast, out, length);
      remoteOpen = false; Serial.println("R/C closed");
    }
    return;
  }
  if (!remoteOpen) {
    uint8_t self[6] = {}; esp_wifi_get_mac(WIFI_IF_STA, self);
    portENTER_CRITICAL(&carRxMux); carRxHead = carRxTail = 0; portEXIT_CRITICAL(&carRxMux);
    remoteCar.open(now, self); remoteOpen = true; remoteKeysDown = 0xff; renderDirty = true;  // keys already down at opening don't count
    Serial.println("R/C open");
  }
  for (;;) {
    CarRx packet;
    portENTER_CRITICAL(&carRxMux);
    const bool got = carRxTail != carRxHead;
    if (got) { packet = carRx[carRxTail]; carRxTail = (carRxTail + 1) % 4; }
    portEXIT_CRITICAL(&carRxMux);
    if (!got) break;
    remoteCar.onPacket(packet.mac, packet.data, packet.length, now);
  }
  if (!espNowActive) return;
  // Keys count only while the screen shows the app: not under the idle clock, a ringing alert or a quarantine.
  remote::Held held;
  if (!idleClockShown && ringingNow() == Ringing::None && !inputQuarantined) {
    held.forward = navUp(); held.back = navDown(); held.spinLeft = navLeft(); held.spinRight = navRight();
    held.slideLeft = physicalKeyAt(2, 2); held.slideRight = physicalKeyAt(4, 2);  // A and D
  }
  // Presses: 1-5 (the top row's second to sixth keys) set the speed, Space sounds the horn. Found by comparing
  // the keys down with the last loop's, since the keyboard's own change flag misses a swap of one key for another.
  uint8_t down = 0;
  if (!idleClockShown && ringingNow() == Ringing::None && !inputQuarantined && remoteCar.car()) {
    for (int step = 1; step <= remote::kSpeedSteps; step++) if (physicalKeyAt(step, 0)) down |= 1 << step;
    if (physicalKeyAt(13, 3)) down |= 1;
  }
  const uint8_t pressed = down & ~remoteKeysDown; remoteKeysDown = down;
  for (int step = 1; step <= remote::kSpeedSteps; step++) if (pressed & (1 << step)) { remoteCar.setSpeed(step); playNextTone(); renderDirty = true; }
  if (pressed & 1) {
    const size_t length = remoteCar.horn(out, sizeof out);
    if (length) esp_now_send(broadcast, out, length);
  }
  const size_t length = remoteCar.service(now, held, out, sizeof out);
  if (length) esp_now_send(broadcast, out, length);
  if (now - remoteDrawnAt >= 250) renderDirty = true;
}

size_t utf8CharacterCount(const String &text) {
  size_t count = 0;
  for (size_t index = 0; index < text.length(); index++)
    if ((static_cast<uint8_t>(text[index]) & 0xC0) != 0x80) count++;
  return count;
}

void setLocalOnlyMode(bool enabled) {
  if (enabled) stopMediaNow();
  localOnlyMode = enabled;
  manualWifiMode = false;
  walkieSocket.disconnect(); walkieInitialized = false; walkieConnected = false;
  if (enabled) {
    WiFi.disconnect(false, false); currentSsid = "";
    esp_wifi_set_channel(kEspNowFallbackChannel, WIFI_SECOND_CHAN_NONE);
    networkStatus = "ESPNOW LOCAL"; walkieStatus = "ESPNOW LOCAL";
  } else {
    wifiResumeRequested = true;
    networkStatus = "WIFI RESUME"; walkieStatus = "RECONNECTING";
  }
  renderDirty = true;
}

// The French keyboard's combinations, generated from french_keyboard.h: what isn't on a keycap.
frkb::Recipe keyHelpRecipes[48];
int keyHelpCount = -1;
constexpr int kKeyHelpRows = 5;
int keyHelpPageCount() {
  if (keyHelpCount < 0) keyHelpCount = std::min(48, frkb::recipes(keyHelpRecipes, 48));
  return (keyHelpCount + kKeyHelpRows - 1) / kKeyHelpRows;
}

void drawKeyHelp() {
  auto &display = uiCanvas; display.fillScreen(TFT_BLACK);
  const int pages = keyHelpPageCount();
  keyHelpPage = std::max(0, std::min(keyHelpPage, pages - 1));
  const String title = String("TOUCHES ") + (keyHelpPage + 1) + "/" + pages;
  drawHeader(title.c_str());
  display.setFont(&fonts::Font0); display.setTextSize(2);
  for (int row = 0; row < kKeyHelpRows; row++) {
    const int index = keyHelpPage * kKeyHelpRows + row;
    if (index >= keyHelpCount) break;
    const int y = 23 + row * 17;
    display.setTextColor(TFT_YELLOW, TFT_BLACK); display.setCursor(8, y); printFont0Text(keyHelpRecipes[index].text);
    display.setTextColor(TFT_WHITE, TFT_BLACK); display.setCursor(32, y); display.print(keyHelpRecipes[index].keys);
  }
  display.setTextSize(1); display.setTextColor(TFT_LIGHTGREY, TFT_BLACK); display.setCursor(6, 111); display.print("SHIFT+LETTRE: MAJUSCULE");
  display.setTextColor(TFT_DARKGREY, TFT_BLACK); display.setCursor(6, 123); display.print("HAUT/BAS PAGE      ENTER RETOUR");
}

void drawLanguage() {
  auto &display = uiCanvas; display.fillScreen(TFT_BLACK); drawHeader(uiText("LANGUAGE", "LANGUE"));
  display.setTextSize(2); display.setTextColor(TFT_YELLOW, TFT_BLACK); display.setCursor(42, 42);
  display.print(languageOverride == "auto" ? uiText("AUTOMATIC", "AUTOMATIQUE") : languageOverride == "fr" ? "FRANCAIS" : "ENGLISH");
  display.setTextSize(1); display.setTextColor(TFT_WHITE, TFT_BLACK); display.setCursor(22, 75);
  if (languageOverride == "auto") display.print(uiText("Uses this room's group", "Selon le groupe du salon"));
  display.setTextColor(TFT_DARKGREY, TFT_BLACK); display.setCursor(6, 116);
  display.print(uiText("LEFT/RIGHT CHANGE   OK BACK", "GAUCHE/DROITE CHANGER OK RETOUR"));
}

void drawChangelog() {
  auto &display = uiCanvas; display.fillScreen(TFT_BLACK); drawHeader(uiText("CHANGELOG", "CHANGEMENTS"));
  changelogSelection = std::max(0, std::min(changelogSelection, kSupaChatChangelogCount - 1));
  const auto &entry = kSupaChatChangelog[changelogSelection];
  display.setTextSize(2); display.setTextColor(TFT_YELLOW, TFT_BLACK); display.setCursor(8, 25); display.print(entry.version);
  display.setTextSize(1); display.setTextColor(TFT_WHITE, TFT_BLACK);
  changelogLineOffset = std::max(0, std::min(changelogLineOffset, std::max(0, entry.lineCount - 4)));
  for (int row = 0; row < 4 && changelogLineOffset + row < entry.lineCount; row++) {
    display.setCursor(12, 49 + row * 13); display.print("- "); display.print(entry.lines[changelogLineOffset + row]);
  }
  display.setTextColor(TFT_DARKGREY, TFT_BLACK); display.setCursor(6, 110);
  display.printf("%d/%d  %d-%d/%d", changelogSelection + 1, kSupaChatChangelogCount,
                 changelogLineOffset + 1, std::min(changelogLineOffset + 4, entry.lineCount), entry.lineCount);
  display.setCursor(6, 122); display.print(uiText("UP/DOWN SCROLL LEFT/RIGHT BUILD", "HAUT/BAS DEFIL. GAUCHE/DROITE VER."));
}

void applyEffectiveLanguage() {
  if (languageOverride == "fr") frenchUi = true;
  else if (languageOverride == "en") frenchUi = false;
  else {
    ListsLock lists;
    auto active = std::find_if(rooms.begin(), rooms.end(), [&](const ChatRoom &room) { return room.id == currentRoomId; });
    frenchUi = active != rooms.end() ? active->defaultLanguage == "fr" : kBuildFrenchDefault;
  }
}

void saveLanguageOverride() {
  preferences.begin("supachat", false); preferences.putString("language", languageOverride); preferences.end();
  applyEffectiveLanguage(); renderDirty = true;
}

void removeLastUtf8Character(String &text) {
  if (text.isEmpty()) return;
  size_t index = text.length() - 1;
  while (index > 0 && (static_cast<uint8_t>(text[index]) & 0xC0) == 0x80) index--;
  text.remove(index);
}

String utf8Tail(const String &text, size_t maximumCharacters) {
  size_t start = text.length();
  size_t count = 0;
  while (start > 0 && count < maximumCharacters) {
    start--;
    if ((static_cast<uint8_t>(text[start]) & 0xC0) != 0x80) count++;
  }
  return text.substring(start);
}

String font0Cp437Text(const String &text) {
  String encoded;
  encoded.reserve(text.length());
  for (size_t index = 0; index < text.length(); index++) {
    const uint8_t first = static_cast<uint8_t>(text[index]);
    if ((first == 0xC3 || first == 0xC2) && index + 1 < text.length()) {
      const uint8_t second = static_cast<uint8_t>(text[index + 1]);
      // The CP437 slot of each letter the French keyboard types. CP437 has no capital À Â È Ê Ë Î Ï Ô
      // Ù Û: Font0 draws those as the plain capital, and the message keeps its accent.
      static const uint8_t kC3[64] = {
          'A', 'A', 'A', 'A', 0x8E, 0x8F, 0x92, 0x80, 'E', 0x90, 'E', 'E', 'I', 'I', 'I', 'I',   // À..Ï
          0, 0xA5, 'O', 'O', 'O', 'O', 0x99, 0, 0, 'U', 'U', 'U', 0x9A, 'Y', 0, 0xE1,           // Ð..ß
          0x85, 0xA0, 0x83, 0, 0x84, 0x86, 0x91, 0x87, 0x8A, 0x82, 0x88, 0x89, 0x8D, 0xA1, 0x8C, 0x8B,  // à..ï
          0, 0xA4, 0x95, 0xA2, 0x93, 0, 0x94, 0xF6, 0, 0x97, 0xA3, 0x96, 0x81, 0, 0, 0x98};     // ð..ÿ
      uint8_t slot = 0;
      if (first == 0xC3 && second >= 0x80 && second < 0xC0) slot = kC3[second - 0x80];
      else if (first == 0xC2) slot = second == 0xAB ? 0xAE : second == 0xBB ? 0xAF : second == 0xB0 ? 0xF8 : second == 0xA8 ? '"' : 0;
      if (slot) { encoded += static_cast<char>(slot); index++; continue; }
    }
    if (first < 0x80) { encoded += static_cast<char>(first); continue; }
    // Any other character takes exactly one cell, as utf8Head and the layouts count it: a curly quote's three
    // bytes drawn as three glyphs ran song names off the screen (runtime emulator card-sync, 2026-11-21).
    const int length = first >= 0xF0 ? 4 : first >= 0xE0 ? 3 : first >= 0xC0 ? 2 : 1;
    uint32_t code = length == 4 ? first & 0x07 : length == 3 ? first & 0x0F : length == 2 ? first & 0x1F : '?';
    for (int extra = 1; extra < length && index + 1 < text.length(); extra++) code = (code << 6) | (static_cast<uint8_t>(text[++index]) & 0x3F);
    char shown = '?';
    if (code == 0x2018 || code == 0x2019 || code == 0x02BC) shown = '\'';
    else if (code == 0x201C || code == 0x201D) shown = '"';
    else if (code == 0x2013 || code == 0x2014 || code == 0x2010 || code == 0x2011) shown = '-';
    else if (code == 0x00A0 || code == 0x202F || code == 0x2009) shown = ' ';
    else if (code == 0x2026) shown = '.';
    encoded += shown;
  }
  return encoded;
}

void printFont0Text(const String &text) {
  const String encoded = font0Cp437Text(text);
  uiCanvas.setAttribute(lgfx::attribute::UTF8_SWITCH, false);
  uiCanvas.cp437(true);
  uiCanvas.print(encoded);
  uiCanvas.setAttribute(lgfx::attribute::UTF8_SWITCH, true);
}

// Emoji recipes, drawn as small pictures in chat: Font0 has no emoji, and these read at 12 px.
// A recipe counts only standing alone (start, space or punctuation either side), so "http://x" stays text.
// Each takes the place of its two letters, so lines wrap and highlight as they did.
const char *const kEmojiCodes[] = {":)", ":(", ";)", ":D", "<3", ":P", ":O", ":/"};
constexpr int kEmojiCodeCount = sizeof(kEmojiCodes) / sizeof(kEmojiCodes[0]);

int emojiAt(const String &text, int at) {
  if (at + 1 >= static_cast<int>(text.length())) return -1;
  auto boundary = [](char c) { return c == ' ' || c == '.' || c == ',' || c == '!' || c == '?'; };
  if (at > 0 && !boundary(text[at - 1])) return -1;
  if (at + 2 < static_cast<int>(text.length()) && !boundary(text[at + 2])) return -1;
  for (int kind = 0; kind < kEmojiCodeCount; kind++)
    if (text[at] == kEmojiCodes[kind][0] && (text[at + 1] == kEmojiCodes[kind][1] || (kEmojiCodes[kind][1] == 'D' && text[at + 1] == 'd') ||
        (kEmojiCodes[kind][1] == 'P' && text[at + 1] == 'p') || (kEmojiCodes[kind][1] == 'O' && text[at + 1] == 'o'))) return kind;
  return -1;
}

void drawEmoji(int kind, int x, int y, uint32_t background) {
  auto &display = uiCanvas;
  const int cx = x + 8, cy = y + 5;
  if (kind == 4) {  // <3: a red heart.
    display.fillCircle(cx - 3, cy - 1, 3, TFT_RED); display.fillCircle(cx + 3, cy - 1, 3, TFT_RED);
    display.fillTriangle(cx - 6, cy, cx + 6, cy, cx, cy + 6, TFT_RED);
    return;
  }
  display.fillCircle(cx, cy, 6, TFT_YELLOW);
  const uint16_t ink = TFT_BLACK;
  // Eyes; a wink closes the right one.
  display.fillRect(cx - 3, cy - 3, 2, 2, ink);
  if (kind == 2) display.drawFastHLine(cx + 1, cy - 2, 3, ink); else display.fillRect(cx + 2, cy - 3, 2, 2, ink);
  switch (kind) {
    case 0: case 2: case 5:  // :)  ;)  :P
      display.drawPixel(cx - 3, cy + 1, ink); display.drawFastHLine(cx - 2, cy + 2, 5, ink); display.drawPixel(cx + 3, cy + 1, ink);
      if (kind == 5) display.fillRect(cx, cy + 3, 2, 2, TFT_RED);
      break;
    case 1:  // :(
      display.drawPixel(cx - 3, cy + 3, ink); display.drawFastHLine(cx - 2, cy + 2, 5, ink); display.drawPixel(cx + 3, cy + 3, ink); break;
    case 3:  // :D
      display.fillRect(cx - 3, cy + 1, 7, 2, ink); display.fillRect(cx - 2, cy + 3, 5, 1, ink); break;
    case 6:  // :O
      display.drawRect(cx - 1, cy + 1, 3, 3, ink); break;
    case 7:  // :/
      display.drawLine(cx - 3, cy + 3, cx + 3, cy + 1, ink); break;
  }
}

// Emoji sent from phones (the app, the web): their code points drawn as our pictures, so a heart a phone
// substituted for "<3" still shows as one. Variation selectors (U+FE0F) and joiners after them are dropped.
// Index into kEmojiCodes, or -1.
int phoneEmoji(uint32_t code) {
  switch (code) {
    case 0x2764: case 0x2665: case 0x2661: case 0x1F496: case 0x1F497: case 0x1F498: case 0x1F499: case 0x1F49A:
    case 0x1F49B: case 0x1F49C: case 0x1F49D: case 0x1F495: case 0x1F493: case 0x1F49E: case 0x1F90D: case 0x1F5A4:
    case 0x1F9E1: case 0x1F970: case 0x1F60D: return 4;                                  // hearts, heart eyes: <3
    case 0x1F642: case 0x263A: case 0x1F60A: case 0x1F600: return 0;                   // :)
    case 0x1F641: case 0x2639: case 0x1F61E: case 0x1F622: case 0x1F62D: return 1;     // :(
    case 0x1F609: return 2;                                                            // ;)
    case 0x1F603: case 0x1F604: case 0x1F601: case 0x1F606: case 0x1F602: case 0x1F923: return 3;  // :D
    case 0x1F61B: case 0x1F61C: case 0x1F61D: return 5;                                // :P
    case 0x1F62E: case 0x1F62F: case 0x1F632: case 0x1F631: return 6;                  // :O
    case 0x1F615: case 0x1F914: return 7;                                              // :/
  }
  return -1;
}

// Lookalikes of a recipe's characters as phones and other keyboards send them: the "<" and "3" of a heart.
// ‹ U+2039, ＜ U+FF1C, 〈 U+3008 count as <; ３ U+FF13 as 3. (Jay, 2026-11-22: a heart on Naomie's device
// stopped drawing; anything but the plain keys was left as text.)
String chatRecipeText(const String &text) {
  String out; out.reserve(text.length());
  for (size_t index = 0; index < text.length();) {
    const uint8_t first = static_cast<uint8_t>(text[index]);
    const int length = first >= 0xF0 ? 4 : first >= 0xE0 ? 3 : first >= 0xC0 ? 2 : 1;
    if (length == 3 && index + 2 < text.length()) {
      const uint32_t code = ((first & 0x0F) << 12) | ((static_cast<uint8_t>(text[index + 1]) & 0x3F) << 6) | (static_cast<uint8_t>(text[index + 2]) & 0x3F);
      if (code == 0x2039 || code == 0xFF1C || code == 0x3008) { out += '<'; index += 3; continue; }
      if (code == 0xFF13) { out += '3'; index += 3; continue; }
    }
    out += text.substring(index, index + length);
    index += length;
  }
  return out;
}

// A chat line: text through Font0, recipes and phone emoji as pictures in a two-letter space.
void printChatText(const String &raw) {
  const String text = chatRecipeText(raw);
  int start = 0;
  auto picture = [&](int kind) {
    const int x = uiCanvas.getCursorX(), y = uiCanvas.getCursorY();
    const int advance = uiCanvas.textWidth("  ");
    drawEmoji(kind, x + (advance - 17) / 2, y, uiCanvas.getTextStyle().back_rgb888);
    uiCanvas.setCursor(x + advance, y);
  };
  for (int at = 0; at < static_cast<int>(text.length());) {
    const uint8_t first = static_cast<uint8_t>(text[at]);
    if (first >= 0xE0 && at + 2 < static_cast<int>(text.length())) {
      const int length = first >= 0xF0 ? 4 : 3;
      uint32_t code = length == 4 ? first & 0x07 : first & 0x0F;
      for (int extra = 1; extra < length && at + extra < static_cast<int>(text.length()); extra++) code = (code << 6) | (static_cast<uint8_t>(text[at + extra]) & 0x3F);
      const int kind = phoneEmoji(code);
      if (kind >= 0 || code == 0xFE0F || code == 0x200D) {
        if (at > start) printFont0Text(text.substring(start, at));
        if (kind >= 0) picture(kind);
        at += length; start = at;
        continue;
      }
    }
    const int kind = emojiAt(text, at);
    if (kind < 0) { at++; continue; }
    if (at > start) printFont0Text(text.substring(start, at));
    picture(kind);
    at += 2; start = at;
  }
  if (start < static_cast<int>(text.length())) printFont0Text(text.substring(start));
}

bool appendKeyboardText(String &target, const char *text, size_t limit, bool byteLimit) {
  const size_t added = strlen(text);
  if (byteLimit ? target.length() + added > limit : utf8CharacterCount(target) + 1 > limit) return false;
  target += text;
  return true;
}

// Chat in French types the CSA layout of french_keyboard.h, read from the keys' positions, since
// the M5 library only knows the English keycaps. Elsewhere, and in English, keys type their keycaps.
void typeFrenchKeys(const Keyboard_Class::KeysState &keys, String &target, size_t limit) {
  const bool shift = keys.shift || keys.ctrl, alt = keys.alt;
  auto out = [&](const char *text) { if (text) appendKeyboardText(target, text, limit, false); };
  for (const auto &key : M5Cardputer.Keyboard.keyList()) frenchTypist.press(key.x, key.y, shift, alt, out);
}

void flushFrenchDeadKey(String &target, size_t limit) {
  frenchTypist.flush([&](const char *text) { appendKeyboardText(target, text, limit, false); });
}

void showChatNotice(const char *english, const char *french) { chatNotice = uiText(english, french); chatNoticeAt = millis(); renderDirty = true; }

// Broadcasts a typed message to devices in radio range. Nothing acknowledges a broadcast at the
// radio level, so serviceNearbySends() repeats it until a nearby device answers with TextAck.
bool broadcastNearbyText(const String &clientId, const String &body) {
  if (!kEspNowEnabled || !meshReady || !espNowActive) return false;
  static const uint8_t broadcast[] = {0xff,0xff,0xff,0xff,0xff,0xff};
  EspNowPacket packet{}; packet.magic = kEspNowMagic; packet.type = static_cast<uint8_t>(EspNowType::Text); packet.sequence = ++espNowSequence;
  strncpy(packet.senderId, kDeviceId, sizeof(packet.senderId) - 1); strncpy(packet.senderName, kDeviceName, sizeof(packet.senderName) - 1);
  currentRoomId.copyTo(packet.roomId, sizeof(packet.roomId));
  strncpy(packet.clientId, clientId.c_str(), sizeof(packet.clientId) - 1);
  const size_t length = std::min<size_t>(body.length(), sizeof(packet.payload));
  if (!encryptMeshPacket(packet, reinterpret_cast<const uint8_t *>(body.c_str()), length)) return false;
  return esp_now_send(broadcast, reinterpret_cast<uint8_t *>(&packet), offsetof(EspNowPacket, payload) + packet.payloadLength) == ESP_OK;
}

void sendNearbyAck(const char *clientId) {
  if (!kEspNowEnabled || !meshReady || !espNowActive) return;
  static const uint8_t broadcast[] = {0xff,0xff,0xff,0xff,0xff,0xff};
  EspNowPacket packet{}; packet.magic = kEspNowMagic; packet.type = static_cast<uint8_t>(EspNowType::TextAck); packet.sequence = ++espNowSequence;
  strncpy(packet.senderId, kDeviceId, sizeof(packet.senderId) - 1); strncpy(packet.senderName, kDeviceName, sizeof(packet.senderName) - 1);
  currentRoomId.copyTo(packet.roomId, sizeof(packet.roomId));
  strncpy(packet.clientId, clientId, sizeof(packet.clientId) - 1);
  const uint8_t marker = 1;
  if (encryptMeshPacket(packet, &marker, 1)) esp_now_send(broadcast, reinterpret_cast<uint8_t *>(&packet), offsetof(EspNowPacket, payload) + packet.payloadLength);
}

void serviceNearbySends() {
  if (chargingModeActive) return;
  std::vector<String> acks;
  xSemaphoreTake(stateMutex, portMAX_DELAY); acks.swap(pendingNearbyAcks); xSemaphoreGive(stateMutex);
  for (const auto &clientId : acks) sendNearbyAck(clientId.c_str());
  if (nearbySends.empty()) return;
  const uint32_t now = millis();
  struct Resend { String clientId, body; };
  std::vector<Resend> resend;
  xSemaphoreTake(stateMutex, portMAX_DELAY);
  for (auto item = nearbySends.begin(); item != nearbySends.end();) {
    if (item->heardBy || item->tries >= kNearbyTries) { item = nearbySends.erase(item); continue; }
    if (outbox::due(now, item->nextAt)) {
      auto message = std::find_if(messages.begin(), messages.end(), [&](const ChatMessage &m) { return m.clientId == item->clientId; });
      if (message != messages.end()) resend.push_back({item->clientId, message->body});
      item->tries++;
      item->nextAt = now + (item->tries >= 6 ? 14000 : 1000u << (item->tries - 1));
    }
    ++item;
  }
  xSemaphoreGive(stateMutex);
  for (const auto &item : resend) broadcastNearbyText(item.clientId, item.body);
}

void sendDraft() {
  flushFrenchDeadKey(draft, kMessageLimit);
  draft.trim(); if (draft.isEmpty()) return;
  ChatMessage message; message.roomId = currentRoomId; message.clientId = nextClientId(); message.authorId = kDeviceId; message.authorName = kDeviceName;
  message.body = draft; message.createdAt = time(nullptr) * 1000LL; message.queued = true; message.state = "queued";
  message.replyToId = replyToMessageId; message.replyAuthor = replyToAuthor; message.replyBody = replyToBody;
  outbox::Entry entry; entry.clientId = message.clientId.c_str(); entry.roomId = message.roomId.c_str(); entry.body = message.body.c_str();
  entry.replyToId = message.replyToId; entry.createdAt = message.createdAt; entry.nextAttemptAt = millis();
  xSemaphoreTake(stateMutex, portMAX_DELAY);
  // A full outbox still sends the message to nearby Cardputers (no Wi-Fi needed) and keeps it on the card as
  // unsent: it joins the outbox for the server once there's room (reconcileOutboxLocked). It used to refuse
  // the message outright, nearby included (Jay, 2026-11-22: "BOITE PLEINE", the kids couldn't send at all).
  const bool full = outboxEntries.size() >= outbox::kMaxEntries;
  if (!full) { outboxEntries.push_back(entry); saveOutboxLocked(); }
  messages.push_back(message); trimHistory(); saveHistoryLocked();
  nearbySends.push_back({message.clientId, millis(), millis(), 0, 0});
  xSemaphoreGive(stateMutex);
  if (full) showChatNotice("OUTBOX FULL: SENT NEARBY ONLY", "BOITE PLEINE: ENVOYE AUX PROCHES");
  serviceNearbySends();
  syncOverride = true;
  draft = ""; historyOffset = 0; replyToMessageId = 0; replyToAuthor = ""; replyToBody = ""; renderDirty = true;
}

void scanForNetworks() {
  manualWifiMode = true; networkStatus = "SCANNING"; scannedNetworks.clear(); networkSelection = 0;
  renderDirty = true; render();
  // The network task may be mid-join or mid-scan; two scans at once make the second fail.
  for (const uint32_t started = millis(); !networkTaskParked && millis() - started < 20000;) delay(50);
  WiFi.disconnect(false, false); delay(100);
  int count = WiFi.scanNetworks(false, true);
  for (int attempt = 0; attempt < 5 && count < 0; attempt++) { delay(1000); count = WiFi.scanNetworks(false, true); }
  for (int index = 0; index < count && scannedNetworks.size() < kScanListLimit; index++) {
    const String ssid = WiFi.SSID(index); if (ssid.isEmpty()) continue;
    auto existing = std::find_if(scannedNetworks.begin(), scannedNetworks.end(),
                                 [&](const ScannedNetwork &item) { return item.ssid == ssid; });
    const ScannedNetwork candidate{ssid, WiFi.RSSI(index), WiFi.encryptionType(index) == WIFI_AUTH_OPEN};
    if (existing == scannedNetworks.end()) scannedNetworks.push_back(candidate);
    else if (candidate.rssi > existing->rssi) *existing = candidate;
  }
  WiFi.scanDelete();
  std::sort(scannedNetworks.begin(), scannedNetworks.end(),
            [](const ScannedNetwork &left, const ScannedNetwork &right) { return left.rssi > right.rssi; });
  networkStatus = scannedNetworks.empty() ? "NO NETWORKS" : "SELECT NETWORK"; renderDirty = true;
}

void selectNetwork() {
  if (scannedNetworks.empty()) return;
  selectedSsid = scannedNetworks[networkSelection].ssid; networkPassword = "";
  {
    ListsLock lists;
    auto saved = std::find_if(wifiProfiles.begin(), wifiProfiles.end(),
                              [&](const WifiProfile &profile) { return profile.ssid == selectedSsid; });
    if (saved != wifiProfiles.end()) networkPassword = saved->password;
  }
  screenMode = ScreenMode::NetworkPassword; networkStatus = "TYPE PASSWORD"; renderDirty = true;
}

void joinSelectedNetwork() {
  networkStatus = "CONNECTING"; renderDirty = true; render();
  WiFi.disconnect(false, false);
  WiFi.begin(selectedSsid.c_str(), networkPassword.c_str());
  const uint32_t started = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - started < 15000) delay(100);
  if (WiFi.status() != WL_CONNECTED) { networkStatus = "FAILED - CHECK PASSWORD"; renderDirty = true; return; }
  currentSsid = WiFi.SSID(); rememberWifi(selectedSsid, networkPassword);
  networkStatus = "SAVED + CONNECTED"; screenMode = ScreenMode::Networks; manualWifiMode = false; wifiResumeRequested = true; renderDirty = true;
}

void openSelectedMenuItem() {
  const int selection = menuSelection;
  if (selection == 0) screenMode = ScreenMode::Chat;
  else if (selection == 1) screenMode = ScreenMode::Rooms;
  else if (selection == 2) { if (!localOnlyMode) syncOverride = true; networkStatus = localOnlyMode ? "ESPNOW LOCAL" : "SYNC REQUESTED"; screenMode = ScreenMode::Chat; }
  else if (selection == 3) { screenMode = ScreenMode::VoiceMessages; walkieStatus = "READY"; }
  else if (selection == 4) { screenMode = ScreenMode::Walkie; walkieStatus = localOnlyMode ? "ESPNOW LOCAL" : "READY TO TALK"; }
  else if (selection == 5) screenMode = ScreenMode::EmojiRecipes;
  else {
    screenMode = ScreenMode::FoxFinding; foxState = FoxState::Selecting; foxPeerSelection = 0;
    // Discovery cannot begin while participants remain on unrelated Wi-Fi
    // channels. Enter the shared ESP-NOW channel before waiting for peers.
    if (!localOnlyMode) {
      foxForcedLocalOnly = true; foxPeerCount = 0; setLocalOnlyMode(true);
    }
    sendEspNowBeacon();
  }
  renderDirty = true;
}

int roomCount() { ListsLock lists; return static_cast<int>(rooms.size()); }

void selectRoom(int next) {
  String nextId, nextName;
  {
    ListsLock lists;
    if (next < 0 || next >= static_cast<int>(rooms.size()) || rooms[next].id == currentRoomId) return;
    nextId = rooms[next].id; nextName = rooms[next].name;
  }
  xSemaphoreTake(stateMutex, portMAX_DELAY);
  saveHistoryLocked();
  currentRoomId = nextId; currentRoomName = nextName; roomSelection = next;
  applyEffectiveLanguage();
  messages.clear(); lastServerId = 0; lastReceiptAt = 0; historyOffset = 0; initialSyncComplete = false;
  historyBeforeId = 0; historyHydratedCount = 0; syncOverride = true;
  loadHistory();
  xSemaphoreGive(stateMutex);
  walkieSocket.disconnect(); walkieInitialized = false; networkStatus = "SWITCHING"; renderDirty = true;
}

void switchRoom(int direction) {
  int target = -1;
  {
    ListsLock lists;
    if (rooms.size() < 2) return;
    int active = 0; for (int index = 0; index < static_cast<int>(rooms.size()); index++) if (rooms[index].id == currentRoomId) active = index;
    target = (active + direction + static_cast<int>(rooms.size())) % static_cast<int>(rooms.size());
  }
  selectRoom(target);
}

String trackPath(const library::Item &item) { return queueFolder + "/" + item.title + ".mp3"; }


void savePlace() {
  const auto *item = nowPlayingItem();
  // While an alarm's song plays, the player's position is the song's, not the book's.
  if (!item || queueCollection != library::Collection::Books || alarmSong != AlarmSong::None) return;
  if (item->onCard) library::saveCardPlace(queueFolder, trackPath(*item), media::positionSeconds());
  else library::saveBookmark(item->id, media::positionSeconds() * 1000);
}

bool mediaOwnsRadio() { return mediaStarting || media::active() || radioOffWanted; }

void stopMediaNow() {
  if (!media::active()) return;
  const auto *item = nowPlayingItem();
  savePlace();
  media::stop();
  const uint32_t started = millis();
  while (media::state() != media::State::Idle && millis() - started < 1500) delay(5);
}

void shrinkChatForPlayback() {
  xSemaphoreTake(stateMutex, portMAX_DELAY);
  if (!chatShrunk && initialSyncComplete && sdReady && messages.size() > kShrunkMessages) {
    saveHistoryLocked();
    messages.erase(messages.begin(), messages.end() - kShrunkMessages);
    messages.shrink_to_fit();
    historyOffset = 0;
    chatShrunk = true;
  }
  xSemaphoreGive(stateMutex);
}

// A book started or resumed at bedtime gets a sleep timer, unless one is already running.
void armBedtimeSleep() {
  struct tm wall{};
  if (sleepTimer.on || queueCollection != library::Collection::Books || !ruleClock(wall) || !clockapps::isBedtime(wall.tm_hour)) return;
  sleepTimer.set(millis(), clockapps::kBedtimeSleepMs);
  Serial.println("SLEEP bedtime timer 30 min");
}

// Fades playback over the timer's last 30 seconds, then pauses it with its place saved.
void serviceSleepTimer() {
  if (!sleepTimer.on) return;
  const uint32_t now = millis();
  const auto state = media::state();
  // Nothing playing or about to: the timer has nothing left to stop.
  if (!media::active() && !mediaStarting && !adjacentWanted) { sleepTimer.cancel(); applyVolumes(); renderDirty = true; return; }
  if (sleepTimer.expired(now)) {
    if (state == media::State::Playing) { media::togglePause(); savePlace(); }
    sleepTimer.cancel();
    applyVolumes();
    Serial.println("SLEEP timer paused playback");
    renderDirty = true; return;
  }
  const uint8_t scale = sleepTimer.fadeScale(now);
  if (scale < 255 && state == media::State::Playing) applyMediaVolume(static_cast<uint8_t>(mediaValue() * scale / 255));
}

// A book playing between 21:20 and 21:30 on a school night: the sleep timer ends at 21:30, and the
// first time each night a banner and a chime say so.
void serviceSchoolNight() {
  const uint32_t now = millis();
  if (!kSchoolNightRules || now - lastSchoolNightCheckAt < 1000) return;
  lastSchoolNightCheckAt = now;
  if (queueCollection != library::Collection::Books || media::state() != media::State::Playing || alarmSong != AlarmSong::None) return;
  struct tm wall{};
  if (!ruleClock(wall)) return;  // An unknown clock never stops a book (README, Design principles).
  const uint32_t stopIn = clockapps::schoolNightStopInMs(wall.tm_wday, wall.tm_hour, wall.tm_min, wall.tm_sec);
  if (!stopIn) return;
  if (!sleepTimer.on || sleepTimer.leftMs(now) > stopIn) { sleepTimer.set(now, stopIn); renderDirty = true; }
  if (schoolNightWarnedDay == wall.tm_yday) return;
  schoolNightWarnedDay = static_cast<int16_t>(wall.tm_yday);
  bannerWarning = clockapps::Warning::SchoolNight; bannerUntil = now + 10000; renderDirty = true;
  applyToneVolume(kVolumeValues[std::max<uint8_t>(systemLevel, 2)]);
  M5Cardputer.Speaker.tone(1319, 150, 0, true); M5Cardputer.Speaker.tone(1760, 250, 0, false);
  lastToneAt = now;
  Serial.println("SCHOOL NIGHT book stops at 21:30");
}

void startQueuedTrack(uint32_t offsetSeconds) {
  const auto *item = nowPlayingItem();
  if (!item) return;
  // The microphone and the speaker share the audio hardware.
  M5Cardputer.Mic.end(); M5Cardputer.Speaker.begin(); applyVolumes();
  // Give the walkie socket's RAM back before the player asks for its own, and chat's
  // messages too: they are on the card, and come back when playback ends.
  mediaStarting = true;
  shrinkChatForPlayback();
  for (const uint32_t started = millis(); walkieInitialized && millis() - started < 1500;) delay(10);
  // The card needs no radio, and the Wi-Fi driver's buffers are the biggest thing the player can get back.
  if (!item->onCard) radioOffWanted = false;
  if (item->onCard) {
    radioOffWanted = true;
    lastCardMediaAt = millis();
    for (const uint32_t started = millis(); !radioIsOff && millis() - started < kRadioOffWaitMs;) delay(10);
  }
  if (queueCollection == library::Collection::Music && item->onCard) loadLyrics(trackPath(*item)); else clearLyrics();
  if (item->onCard) media::playFile(trackPath(*item), offsetSeconds);
  else media::play(library::streamUrl(item->id, queueCollection, offsetSeconds), offsetSeconds);
  mediaStarting = false;
  lastBookmarkAt = millis();
  armBedtimeSleep();
}

// A media app asks for its tasks; they start once any secure connection in flight has
// finished, and until then its first request waits in the queue with LOADING on the screen.
void startMediaTasks() { mediaTasksWanted = true; os::holdSecure(true); library::stopCardSync(0); }

// The alarm's song is chosen from the card's music only: it has to play with no network.
void openAlarmSoundPicker() {
  alarmSoundPick = static_cast<int8_t>(alarmRow);
  libraryCollection = library::Collection::Music; libraryOffset = 0;
  os::setMediaOwner(os::Owner::Music);
  startMediaTasks();
  library::forget();
  libraryView = LibraryView::CardAlbums; libraryTitle = uiText("ALARM SONG", "SON DU REVEIL");
  libraryItems.clear(); librarySelection = 0;
  screenMode = ScreenMode::Library; renderDirty = true;
  library::requestCardAlbums(library::Collection::Music);
}

// Back to the alarm list, with the song (or "" for the beeps) set when one was chosen.
void closeAlarmSoundPicker(bool chosen, const String &path) {
  if (chosen && alarmSoundPick >= 0 && alarmSoundPick < alarms.count) {
    alarmSounds[alarmSoundPick] = path; saveClockSettings();
    Serial.printf("ALARM %d sound %s\n", alarmSoundPick, path.length() ? path.c_str() : "beeps");
  }
  if (alarmSoundPick >= 0) alarmRow = static_cast<uint8_t>(alarmSoundPick);
  alarmSoundPick = -1; alarmColumn = AlarmColumn::Sound;
  library::forget(); std::vector<library::Item>().swap(libraryItems);
  screenMode = ScreenMode::Alarm; renderDirty = true;
}

os::Owner ownerBeforeAlarmSong = os::Owner::Music;

// Asks for the player's task and the radio's RAM; serviceAlarmSong starts the song once they are free.
void beginAlarmSong() {
  ownerBeforeAlarmSong = os::mediaOwner();
  os::setMediaOwner(os::Owner::Music); playingOwner = os::Owner::Music;
  alarmSong = AlarmSong::Starting; alarmSongAt = millis(); alarmSongHeard = false;
  mediaStarting = true; radioOffWanted = true; lastCardMediaAt = millis();
  startMediaTasks();
  Serial.printf("ALARM song starting %s\n", alarmSounds[alarms.ringing].c_str());
}

void waitForPlayerIdle() {
  for (const uint32_t started = millis(); media::state() != media::State::Idle && media::state() != media::State::Failed && millis() - started < 1500;) delay(5);
}

void stopAlarmSong() {
  if (alarmSong == AlarmSong::None) return;
  if (media::active()) { media::stop(); waitForPlayerIdle(); }
  alarmSong = AlarmSong::None; mediaStarting = false;
  os::setMediaOwner(ownerBeforeAlarmSong);
  applyVolumes();
  renderDirty = true;
}

void failAlarmSong(const char *why) {
  if (media::active()) { media::stop(); waitForPlayerIdle(); }
  alarmSong = AlarmSong::Failed; mediaStarting = false;
  Serial.printf("ALARM song failed, beeps instead: %s\n", why && *why ? why : "?");
}

void serviceAlarmSong() {
  if (alarmSong == AlarmSong::None || alarmSong == AlarmSong::Failed) return;
  if (ringingNow() != Ringing::Alarm || alarms.ringing < 0 || alarms.ringing >= alarms.count) { stopAlarmSong(); return; }
  const uint32_t now = millis();
  const String &path = alarmSounds[alarms.ringing];
  if (alarmSong == AlarmSong::Starting) {
    if (mediaTasksWanted || !radioIsOff) {
      if (now - alarmSongAt > kAlarmSongStartMs) failAlarmSong(mediaTasksWanted ? "player not started" : "radio still on");
      return;
    }
    if (!SD.exists(path)) { failAlarmSong("song not on the card"); return; }
    M5Cardputer.Mic.end(); M5Cardputer.Speaker.begin();
    shrinkChatForPlayback();
    media::playFile(path, 0);
    alarmSong = AlarmSong::Playing; alarmSongAt = now;
    Serial.println("ALARM song playing");
    return;
  }
  const auto state = media::state();
  if (state == media::State::Playing) { alarmSongAt = now; alarmSongHeard = true; return; }
  if (state == media::State::Ended) { media::stop(); waitForPlayerIdle(); media::playFile(path, 0); alarmSongAt = now; return; }  // Again until stopped.
  if (state == media::State::Failed) failAlarmSong(media::failure());
  else if (now - alarmSongAt > kAlarmSongStartMs) failAlarmSong("song never started");
}

// ---- Morning Overview (docs/morning-overview.md, part B) ----
// After the first snooze or stop of a morning alarm: the day's brief, spoken (Piper, rendered on paqman) and
// written, and an AGENDA to re-read. Both languages are on the card, so LANGUAGE works offline. With no brief
// the screens still show the date (by the clock's tier), the alarms and the school-night stop.
struct MorningEvent { String time; String text[2]; };
struct MorningBrief {
  bool loaded = false;
  String date, version;
  String weather[2], speech[2];
  uint16_t audioSeconds[2] = {0, 0};
  std::vector<MorningEvent> events;
};
MorningBrief morningBrief;
morning::Trigger morningTrigger;
enum class MorningAudio : uint8_t { None, Starting, Playing };
MorningAudio morningAudio = MorningAudio::None;
uint32_t morningAudioAt = 0;
String morningAudioFile;
const char *morningAudioNote = "";
int morningScroll = 0;
int agendaScroll = 0;
volatile bool morningReload = true;     // The network task got a new brief: the loop reads it again.
volatile bool morningFetchNow = true;   // Fetch at the first chance after the boot's first two minutes.
uint32_t lastMorningFetchAt = 0;
constexpr uint32_t kMorningFetchEveryMs = 30 * 60000u;
constexpr uint32_t kMorningFirstFetchMs = 2 * 60000u;
constexpr char kMorningFolder[] = "/morning";
constexpr char kMorningIndex[] = "/morning/index.txt";  // The dates on the card, one a line: no folder walk.
constexpr int kMorningLines = 4;      // Font0 x2 lines between the date and the status line
constexpr int kMorningLineChars = 19;

int morningLanguage() { return frenchUi ? 0 : 1; }
const char *morningLanguageCode() { return frenchUi ? "fr" : "en"; }
String morningAudioPath(const String &date, const char *language) { return String(kMorningFolder) + "/" + date + "." + language + ".mp3"; }

// Today as YYYY-MM-DD, or empty when the clock is unknown (a guess after a power loss can be days off).
String morningToday() {
  struct tm now{};
  if (clockTier() == clocktrust::Tier::Unknown || !wallClock(now)) return "";
  char text[12];
  snprintf(text, sizeof(text), "%04d-%02d-%02d", now.tm_year + 1900, now.tm_mon + 1, now.tm_mday);
  return text;
}

std::vector<std::string> readMorningIndex() {
  std::vector<std::string> dates;
  if (!sdReady) return dates;
  File index = SD.open(kMorningIndex, FILE_READ);
  if (!index) return dates;
  while (index.available() && dates.size() < 16) {
    const String line = index.readStringUntil('\n');
    if (line.length() >= 10) dates.push_back(std::string(line.c_str(), 10));
  }
  index.close();
  return dates;
}

bool parseMorningBrief(const String &json, MorningBrief &brief) {
  JsonDocument document;
  if (deserializeJson(document, json)) return false;
  brief = MorningBrief();
  brief.date = String(document["date"] | ""); brief.version = String(document["version"] | "");
  if (brief.date.length() != 10) return false;
  const char *const languages[2] = {"fr", "en"};
  for (int language = 0; language < 2; language++) {
    JsonObjectConst part = document[languages[language]].as<JsonObjectConst>();
    brief.weather[language] = String(part["weather"] | ""); brief.speech[language] = String(part["speech"] | "");
    brief.audioSeconds[language] = part["audio_s"] | 0;
  }
  for (JsonObjectConst event : document["events"].as<JsonArrayConst>()) {
    if (brief.events.size() >= 12) break;
    MorningEvent item; item.time = String(event["time"] | "");
    item.text[0] = String(event["fr"] | ""); item.text[1] = String(event["en"] | "");
    brief.events.push_back(item);
  }
  brief.loaded = true;
  return true;
}

// The brief to show: today's, else the newest before it, else the newest of all when the date is unknown.
void loadMorningBrief() {
  morningBrief = MorningBrief();
  const std::vector<std::string> dates = readMorningIndex();
  const String today = morningToday();
  const int pick = morning::pickBrief(dates, today.length() ? today.c_str() : nullptr);
  if (pick < 0) return;
  File file = SD.open(String(kMorningFolder) + "/" + dates[pick].c_str() + ".json", FILE_READ);
  if (!file) return;
  String json; json.reserve(file.size() + 1);
  while (file.available()) json += static_cast<char>(file.read());
  file.close();
  if (!parseMorningBrief(json, morningBrief)) { morningBrief = MorningBrief(); Serial.printf("MORNING brief %s unreadable\n", dates[pick].c_str()); return; }
  Serial.printf("MORNING brief %s (%s) loaded, today %s\n", morningBrief.date.c_str(), morningBrief.version.c_str(), today.length() ? today.c_str() : "unknown");
}

void stopMorningAudio() {
  if (morningAudio == MorningAudio::None) return;
  if (media::active()) { media::stop(); waitForPlayerIdle(); }
  morningAudio = MorningAudio::None; mediaStarting = false;
  applyVolumes();
  renderDirty = true;
  Serial.println("MORNING audio stopped");
}

// Asks for the player's task and the radio's RAM, as the alarm's song does; serviceMorningAudio plays it.
void startMorningAudio() {
  morningAudioNote = "";
  if (!morningBrief.loaded) { morningAudioNote = uiText("NO REPORT YET: NEEDS WI-FI", "PAS ENCORE DE BULLETIN: WI-FI"); return; }
  morningAudioFile = morningAudioPath(morningBrief.date, morningLanguageCode());
  // The text shows anyway; its sound comes with the next Wi-Fi sync (v0.69).
  if (!sdReady || !SD.exists(morningAudioFile)) { morningAudioNote = uiText("SOUND NEEDS A WI-FI SYNC", "SON: IL FAUT UNE SYNCHRO WI-FI"); return; }
  if (alarmSong != AlarmSong::None) stopAlarmSong();
  if (media::active()) stopMediaNow();
  os::setMediaOwner(os::Owner::Music); playingOwner = os::Owner::Music;
  morningAudio = MorningAudio::Starting; morningAudioAt = millis();
  mediaStarting = true; radioOffWanted = true; lastCardMediaAt = millis();
  startMediaTasks();
  renderDirty = true;
  Serial.printf("MORNING audio starting %s\n", morningAudioFile.c_str());
}

void serviceMorningAudio() {
  if (morningAudio == MorningAudio::None) return;
  const uint32_t now = millis();
  if (morningAudio == MorningAudio::Starting) {
    if (mediaTasksWanted || !radioIsOff) {
      if (now - morningAudioAt > kAlarmSongStartMs) { morningAudioNote = uiText("SOUND DID NOT START", "LE SON N'A PAS DEMARRE"); stopMorningAudio(); }
      return;
    }
    M5Cardputer.Mic.end(); M5Cardputer.Speaker.begin();
    // Media, at the middle step at least: the kid just woke up and the volume may be at 0 from last night.
    applyMediaVolume(mediaChannelValue(std::max<uint8_t>(mediaLevel, kMediaSteps / 2)));
    shrinkChatForPlayback();
    media::playFile(morningAudioFile, 0);
    morningAudio = MorningAudio::Playing; morningAudioAt = now; mediaStarting = false;
    Serial.println("MORNING audio playing");
    renderDirty = true; return;
  }
  const auto state = media::state();
  // Once a second for the position: drawing less leaves the decoder its time.
  if (state == media::State::Playing || state == media::State::Paused) { lastCardMediaAt = now; if (now - lastRenderAt >= 1000) renderDirty = true; return; }
  if (state == media::State::Connecting && now - morningAudioAt < kAlarmSongStartMs) return;
  if (state == media::State::Failed) morningAudioNote = media::failure();
  stopMorningAudio();
}

// The first snooze or stop of a morning alarm, once a day: the overview, spoken the first time.
void morningAfterAlarm(uint8_t alarmHour) {
  struct tm now{};
  if (!wallClock(now)) return;
  const morning::Action action = morning::onAlarmHandled(morningTrigger, static_cast<int16_t>(now.tm_yday), alarmHour);
  Serial.printf("MORNING after alarm %02u:xx open=%d play=%d\n", alarmHour, action.open, action.play);
  if (!action.open) return;
  loadMorningBrief();
  setIdleClock(false);
  screenMode = ScreenMode::Morning; morningScroll = 0; agendaScroll = 0; renderDirty = true;
  if (action.play) startMorningAudio();
}

// The date line both screens share, by the clock's tier: a brief from another day says whose day it is.
void drawMorningDate(int y) {
  auto &display = uiCanvas;
  const int language = frenchUi ? 1 : 0;
  const clocktrust::Tier tier = clockTier();
  const String today = morningToday();
  display.setTextSize(1); display.setCursor(6, y);
  struct tm now{};
  if (tier == clocktrust::Tier::Unknown || !wallClock(now)) {
    display.setTextColor(TFT_ORANGE, TFT_BLACK); display.print(uiText("DATE UNKNOWN: NEEDS WI-FI", "DATE INCONNUE: IL FAUT LE WI-FI"));
  } else {
    display.setTextColor(TFT_WHITE, TFT_BLACK);
    display.printf("%s %d %s", kDayNames[language][now.tm_wday], now.tm_mday, kMonthNames[language][now.tm_mon]);
    if (tier == clocktrust::Tier::Estimated) { display.setTextColor(TFT_YELLOW, TFT_BLACK); display.print(" "); printFont0Text(uiText("(ESTIMATED)", "(ESTIMÉ)")); }
  }
  if (morningBrief.loaded && morningBrief.date != today) {
    // An older brief (no Wi-Fi since), or any brief when the date is unknown: its own date, so nobody
    // takes yesterday's weather for today's.
    int year = 0, month = 0, day = 0;
    sscanf(morningBrief.date.c_str(), "%d-%d-%d", &year, &month, &day);
    display.setTextColor(TFT_YELLOW, TFT_BLACK); display.setCursor(6, y + 10);
    display.printf("%s %d %s", uiText("REPORT OF", "BULLETIN DU"), day, month >= 1 && month <= 12 ? kMonthNames[language][month - 1] : "?");
  }
}

void wrapInto(const String &text, uint16_t colour, std::vector<String> &lines, std::vector<uint16_t> &colours) {
  for (const morning::Range &range : morning::wrap(text.c_str(), kMorningLineChars)) {
    lines.push_back(text.substring(range.start, range.end)); colours.push_back(colour);
  }
}

// The text the kid hears, or what the device knows by itself when no brief has come.
void morningTextLines(std::vector<String> &lines, std::vector<uint16_t> &colours) {
  const int language = morningLanguage();
  if (morningBrief.loaded && morningBrief.speech[language].length()) { wrapInto(morningBrief.speech[language], TFT_WHITE, lines, colours); return; }
  wrapInto(uiText("No morning report on the card yet. It comes over Wi-Fi.", "Pas encore de bulletin sur la carte. Il arrive par le Wi-Fi."), TFT_DARKGREY, lines, colours);
}

// The day's events, the weather note first, then what the device knows itself: today's alarms that are
// still to ring and, on a school night, the book stop.
void agendaLines(std::vector<String> &lines, std::vector<uint16_t> &colours) {
  const int language = morningLanguage();
  if (morningBrief.loaded && morningBrief.weather[language].length()) wrapInto(morningBrief.weather[language], TFT_CYAN, lines, colours);
  if (morningBrief.loaded)
    for (const MorningEvent &event : morningBrief.events) {
      const String &text = event.text[morning::eventLanguage(event.text[language].c_str(), language)];
      wrapInto(event.time.length() ? event.time + " " + text : text, TFT_WHITE, lines, colours);
    }
  struct tm now{};
  if (alarmClock(now)) {
    // Today's rings as they will happen: a SCHOOL alarm moved earlier or quiet by the school days.
    const long today = wallDay(now);
    for (int row = 0; row < alarms.count; row++) {
      const int at = alarms.entries[row].ringMinute(today, now.tm_wday, &schoolDays);
      if (at < 0 || at <= now.tm_hour * 60 + now.tm_min) continue;
      char text[32]; snprintf(text, sizeof(text), "%02d:%02d %s", at / 60, at % 60, uiText("Alarm", "Réveil"));
      wrapInto(text, TFT_GREEN, lines, colours);
    }
    const char letter = schoolDays.kind(today);
    if (letter == 'N' || letter == 'G') {
      const String reason = schoolReason(today);
      if (reason.length()) wrapInto(letter == 'N' ? String(uiText("No school: ", "Pas d'école : ")) + reason : reason, TFT_CYAN, lines, colours);
    }
    if (kSchoolNightRules && clockapps::schoolNightStopInMs(now.tm_wday, 21, 20, 0) > 0)
      wrapInto(uiText("21:30 Book stops (school night)", "21:30 Livre arrêté (soir d'école)"), TFT_ORANGE, lines, colours);
  }
  if (lines.empty()) wrapInto(uiText("Nothing on the agenda.", "Rien à l'agenda."), TFT_DARKGREY, lines, colours);
}

void drawMorning() {
  auto &display = uiCanvas; display.fillScreen(TFT_BLACK); drawHeader(uiText("MORNING", "BONJOUR"));
  drawMorningDate(23);
  // Broken into lines once per brief and language, not on every frame while it plays.
  static std::vector<String> lines; static std::vector<uint16_t> colours; static String linesFor;
  const String key = morningBrief.version + morningBrief.date + (frenchUi ? "fr" : "en") + (morningBrief.loaded ? "1" : "0");
  if (key != linesFor) { lines.clear(); colours.clear(); morningTextLines(lines, colours); linesFor = key; }
  const int top = morningBrief.loaded && morningBrief.date != morningToday() ? 44 : 38;
  const int rows = top == 44 ? kMorningLines - 1 : kMorningLines;
  morningScroll = std::max(0, std::min(morningScroll, std::max(0, static_cast<int>(lines.size()) - rows)));
  auto &canvas = uiCanvas; canvas.setTextSize(2);
  for (int row = 0; row < rows && morningScroll + row < static_cast<int>(lines.size()); row++) {
    canvas.setTextColor(colours[morningScroll + row], TFT_BLACK); canvas.setCursor(6, top + row * 17); printFont0Text(lines[morningScroll + row]);
  }
  canvas.setTextSize(1);
  // The line above the keys: the sound, or where in the text.
  display.setCursor(6, 112);
  if (morningAudio == MorningAudio::Playing) {
    const unsigned position = media::positionSeconds(), length = morningBrief.audioSeconds[morningLanguage()];
    display.setTextColor(TFT_GREEN, TFT_BLACK);
    display.printf("%s %u:%02u / %u:%02u", uiText("PLAYING", "LECTURE"), position / 60, position % 60, length / 60, length % 60);
  } else if (morningAudio == MorningAudio::Starting) {
    display.setTextColor(TFT_GREEN, TFT_BLACK); display.print(uiText("STARTING...", "DEMARRAGE..."));
  } else if (*morningAudioNote) {
    display.setTextColor(TFT_ORANGE, TFT_BLACK); printFont0Text(morningAudioNote);
  } else {
    display.setTextColor(TFT_DARKGREY, TFT_BLACK);
    display.printf("%s %d-%d/%d", uiText("LINES", "LIGNES"), lines.empty() ? 0 : morningScroll + 1, std::min(morningScroll + rows, static_cast<int>(lines.size())), static_cast<int>(lines.size()));
  }
  display.setTextColor(TFT_DARKGREY, TFT_BLACK); display.setCursor(3, 123);
  display.print(morningAudio == MorningAudio::None ? uiText("UP/DOWN READ ENTER PLAY RIGHT AGENDA", "HAUT/BAS LIRE ENTER JOUER DROITE AGENDA")
                                                   : uiText("UP/DOWN READ ENTER STOP RIGHT AGENDA", "HAUT/BAS LIRE ENTER ARRET DROITE AGENDA"));
}

void drawAgenda() {
  auto &display = uiCanvas; display.fillScreen(TFT_BLACK); drawHeader("AGENDA");
  drawMorningDate(23);
  std::vector<String> lines; std::vector<uint16_t> colours;
  agendaLines(lines, colours);
  const int top = morningBrief.loaded && morningBrief.date != morningToday() ? 44 : 38;
  const int rows = top == 44 ? kMorningLines - 1 : kMorningLines;
  agendaScroll = std::max(0, std::min(agendaScroll, std::max(0, static_cast<int>(lines.size()) - rows)));
  display.setTextSize(2);
  for (int row = 0; row < rows && agendaScroll + row < static_cast<int>(lines.size()); row++) {
    display.setTextColor(colours[agendaScroll + row], TFT_BLACK); display.setCursor(6, top + row * 17); printFont0Text(lines[agendaScroll + row]);
  }
  display.setTextSize(1); display.setTextColor(TFT_DARKGREY, TFT_BLACK); display.setCursor(6, 112);
  display.printf("%s %d-%d/%d", uiText("LINES", "LIGNES"), lines.empty() ? 0 : agendaScroll + 1, std::min(agendaScroll + rows, static_cast<int>(lines.size())), static_cast<int>(lines.size()));
  display.setCursor(6, 123); display.print(uiText("UP/DOWN READ   LEFT MORNING", "HAUT/BAS LIRE  GAUCHE BONJOUR"));
}

bool goBackFromApp();
bool handleMorningKeys(const Keyboard_Class::KeysState &keys, bool goUp, bool goDown, bool goLeft, bool goRight) {
  int &scroll = screenMode == ScreenMode::Morning ? morningScroll : agendaScroll;
  if (goUp) { if (scroll > 0) scroll--; else { playDeniedTone(); return false; } }
  else if (goDown) scroll++;  // drawn clamped
  else if (screenMode == ScreenMode::Morning && goRight) { screenMode = ScreenMode::Agenda; agendaScroll = 0; }
  else if (screenMode == ScreenMode::Agenda && goLeft) { screenMode = ScreenMode::Morning; }
  else if (screenMode == ScreenMode::Morning && goLeft) { goBackFromApp(); }
  else if (screenMode == ScreenMode::Morning && keys.enter) { if (morningAudio == MorningAudio::None) startMorningAudio(); else stopMorningAudio(); }
  else return false;
  renderDirty = true; return true;
}

bool downloadToCard(const String &path, const String &file, int expectedBytes);

// Smart alarms' table on the card (docs/smart-alarms.md). The network task replaces the file; the loop reads it.
constexpr char kSchoolDaysFile[] = "/supachat-days.json";
volatile bool schoolDaysReload = true;
String schoolDaysVersion;
long schoolReasonDay = -2;
bool schoolReasonFrench = false;
String schoolReasonText;

// A table file read into `table`; false (table empty) if it is missing, unreadable or not a whole valid table.
// The reasons stay on the card: only the letters and the shifts are kept in RAM (about 400 bytes).
bool readSchoolDays(const String &path, schooldays::Table &table, String &version) {
  table.clear(); version = "";
  File file = SD.open(path, FILE_READ);
  if (!file) return false;
  JsonDocument filter; filter["version"] = true; filter["from"] = true; filter["days"] = true; filter["shift"] = true;
  JsonDocument document;
  const DeserializationError error = deserializeJson(document, file, DeserializationOption::Filter(filter));
  file.close();
  if (error) { Serial.printf("SCHOOL days %s unreadable: %s\n", path.c_str(), error.c_str()); return false; }
  std::vector<std::pair<std::string, int>> shifts;
  for (JsonPairConst pair : document["shift"].as<JsonObjectConst>()) shifts.push_back({pair.key().c_str(), pair.value().as<int>()});
  if (!schooldays::build(table, document["from"] | "", document["days"] | "", shifts)) { Serial.printf("SCHOOL days %s refused\n", path.c_str()); return false; }
  version = String(document["version"] | "");
  return true;
}

void loadSchoolDays() {
  schoolReasonDay = -2;
  if (!sdReady || !readSchoolDays(kSchoolDaysFile, schoolDays, schoolDaysVersion)) return;
  Serial.printf("SCHOOL days %s, %u days, %u earlier\n", schoolDaysVersion.c_str(),
                static_cast<unsigned>(schoolDays.days.size()), static_cast<unsigned>(schoolDays.shifts.size()));
}

// Why `day` is off, or a ped day: the parent's words from the table, in the screen's language when there.
// Read from the card once a day (and after a new table or a language change), not on every frame.
String schoolReason(long day) {
  if (day == schoolReasonDay && schoolReasonFrench == frenchUi) return schoolReasonText;
  schoolReasonDay = day; schoolReasonFrench = frenchUi; schoolReasonText = "";
  if (!sdReady || schoolDays.empty() || !schoolDays.kind(day)) return "";
  File file = SD.open(kSchoolDaysFile, FILE_READ);
  if (!file) return "";
  JsonDocument filter; filter["why"][0] = true;
  JsonDocument document;
  const DeserializationError error = deserializeJson(document, file, DeserializationOption::Filter(filter));
  file.close();
  if (error) return "";
  const char *language = frenchUi ? "fr" : "en", *other = frenchUi ? "en" : "fr";
  for (JsonObjectConst reason : document["why"].as<JsonArrayConst>()) {
    if (day < schooldays::parseDate(reason["from"] | "") || day > schooldays::parseDate(reason["to"] | "")) continue;
    const char *text = reason[language] | "";
    schoolReasonText = *text ? text : (reason[other] | "");
    break;
  }
  return schoolReasonText;
}

// On the network task: the table, whole, every time briefs are checked. A device with none gets a 404 and keeps
// whatever its card has.
// Only a whole valid table replaces the card's, and only when its version changed (no card write every 30 min).
void fetchSchoolDays() {
  const String fresh = String(kSchoolDaysFile) + ".new";
  if (!downloadToCard("/api/device/school-days", fresh, 0)) return;
  schooldays::Table table; String version, current;
  if (!readSchoolDays(fresh, table, version)) { SD.remove(fresh); return; }
  { schooldays::Table old; readSchoolDays(kSchoolDaysFile, old, current); }
  if (version.length() && version == current) { SD.remove(fresh); return; }
  SD.remove(kSchoolDaysFile);
  if (SD.rename(fresh, kSchoolDaysFile)) { schoolDaysReload = true; Serial.printf("SCHOOL days %s saved\n", version.c_str()); }
}

// On the network task, while on Wi-Fi with nothing playing: today's and tomorrow's briefs onto the card.
bool downloadToCard(const String &path, const String &file, int expectedBytes) {
  vTaskDelay(pdMS_TO_TICKS(250));  // between handshakes, as above
  const os::SecureLease lease(os::Priority::Background);
  if (!lease.held) return false;
  WiFiClientSecure client;
  if (!openServer(client, kSecureConnectTimeoutMs)) return false;
  HTTPClient http; http.setTimeout(35000); http.setReuse(false);
  if (!http.begin(client, String(kApiBase) + path)) return false;
  http.addHeader("Authorization", "Bearer " + deviceToken);
  const int status = http.GET(); const int length = http.getSize();
  if (status != 200 || length <= 0 || length > 700000 || (expectedBytes > 0 && length != expectedBytes)) {
    Serial.printf("MORNING fetch %s status=%d length=%d want=%d\n", path.c_str(), status, length, expectedBytes); http.end(); return false;
  }
  const String temporary = file + ".part";
  SD.remove(temporary);
  File out = SD.open(temporary, FILE_WRITE);
  if (!out) { http.end(); return false; }
  WiFiClient *stream = http.getStreamPtr();
  uint8_t buffer[1024];
  int remaining = length;
  os::Pacer pacer;
  uint32_t lastByteAt = millis();
  while (remaining > 0 && millis() - lastByteAt < 15000) {
    const int ready = stream->available();
    if (ready <= 0) { if (!client.connected()) break; vTaskDelay(pdMS_TO_TICKS(5)); continue; }
    const int got = stream->readBytes(buffer, std::min<int>(std::min<int>(ready, sizeof(buffer)), remaining));
    if (got <= 0) continue;
    if (out.write(buffer, got) != static_cast<size_t>(got)) break;
    remaining -= got; lastByteAt = millis();
    pacer.step();
  }
  out.close(); http.end();
  if (remaining != 0) { SD.remove(temporary); Serial.printf("MORNING fetch %s cut short, %d left\n", path.c_str(), remaining); return false; }
  SD.remove(file);
  return SD.rename(temporary, file);
}

void serviceMorningDownload() {
  if (!sdReady || !initialSyncComplete || chargingModeActive || mediaOwnsRadio()) return;
  // Not in the boot's burst of secure connections: chat catches up first (the cards keep yesterday's brief anyway).
  if (millis() < kMorningFirstFetchMs) return;
  if (!morningFetchNow && millis() - lastMorningFetchAt < kMorningFetchEveryMs) return;
  morningFetchNow = false; lastMorningFetchAt = millis();
  // A handshake is about 1.5 s of software ECC on core 0, and chat's sync has just done its own: a second's
  // pause lets core 0's idle task run, or the two back to back starve the watchdog (runtime emulator, watchdog
  // and charge-normal). Every 30 minutes, so the second costs nothing.
  vTaskDelay(pdMS_TO_TICKS(1000));
  fetchSchoolDays();
  String response; int status = 0;
  requestJson("/api/device/morning", "GET", "", response, status);
  if (status != 200) { if (status != 404) Serial.printf("MORNING list status=%d\n", status); return; }
  JsonDocument document;
  if (deserializeJson(document, response)) return;
  if (!SD.exists(kMorningFolder)) SD.mkdir(kMorningFolder);
  std::vector<std::string> dates = readMorningIndex();
  bool changed = false;
  for (JsonObjectConst entry : document["briefs"].as<JsonArrayConst>()) {
    const String date = String(entry["date"] | ""), version = String(entry["version"] | "");
    if (date.length() != 10 || version.isEmpty()) continue;
    const String jsonFile = String(kMorningFolder) + "/" + date + ".json";
    // The stored copy is current when its version matches and both sounds are whole.
    bool current = false;
    {
      File existing = SD.open(jsonFile, FILE_READ);
      if (existing) {
        String json; while (existing.available() && json.length() < 4200) json += static_cast<char>(existing.read());
        existing.close();
        MorningBrief stored;
        current = parseMorningBrief(json, stored) && stored.version == version;
        for (const char *language : {"fr", "en"}) {
          const int bytes = entry[String(language) + "_bytes"] | 0;
          File audio = SD.open(morningAudioPath(date, language), FILE_READ);
          if (bytes > 0 && (!audio || static_cast<int>(audio.size()) != bytes)) current = false;
          if (audio) audio.close();
        }
      }
    }
    if (current) continue;
    bool whole = downloadToCard("/api/device/morning/" + date, jsonFile + ".new", 0);
    for (const char *language : {"fr", "en"}) {
      const int bytes = entry[String(language) + "_bytes"] | 0;
      if (whole && bytes > 0) whole = downloadToCard("/api/device/morning/" + date + "/" + language + ".mp3", morningAudioPath(date, language), bytes);
    }
    // The text goes in last, so a brief on the card always has its sounds.
    if (whole) { SD.remove(jsonFile); whole = SD.rename(jsonFile + ".new", jsonFile); }
    Serial.printf("MORNING brief %s %s %s\n", date.c_str(), version.c_str(), whole ? "saved" : "failed");
    if (!whole) { morningFetchNow = false; lastMorningFetchAt = millis() - kMorningFetchEveryMs + 5 * 60000u; continue; }  // again in 5 min
    if (std::find(dates.begin(), dates.end(), std::string(date.c_str())) == dates.end()) dates.push_back(date.c_str());
    changed = true;
  }
  // Three days kept: older briefs and their sounds go.
  const String today = morningToday();
  if (today.length()) {
    for (auto date = dates.begin(); date != dates.end();) {
      if (!morning::expired(date->c_str(), today.c_str())) { ++date; continue; }
      SD.remove(String(kMorningFolder) + "/" + date->c_str() + ".json");
      for (const char *language : {"fr", "en"}) SD.remove(morningAudioPath(date->c_str(), language));
      date = dates.erase(date); changed = true;
    }
  }
  if (!changed) return;
  File index = SD.open(String(kMorningIndex) + ".new", FILE_WRITE);
  if (!index) return;
  for (const std::string &date : dates) index.printf("%s\n", date.c_str());
  index.close();
  SD.remove(kMorningIndex); SD.rename(String(kMorningIndex) + ".new", kMorningIndex);
  morningReload = true;
}

void openLibraryList(LibraryView view, const String &title) {
  libraryView = view; libraryTitle = title; libraryItems.clear(); librarySelection = 0;
  screenMode = ScreenMode::Library; renderDirty = true;
}

void enterMusic(LibraryView view) {
  libraryCollection = library::Collection::Music; libraryView = view;
  os::setMediaOwner(os::Owner::Music);
  startMediaTasks();
  // Surprise's next songs, asked for when the last one ended, still come.
  if (!vibeRefill) library::forget();
  vibeWanted = PlaySource::List; vibeNotice = "";
  libraryItems.clear(); librarySelection = 0;
  screenMode = ScreenMode::Library; renderDirty = true;
}

// MUSIC: PLAY LIKED, SURPRISE ME, MORE (drawMusicVibe). Opens on the choice playing, if one is.
void openMusicRoot() {
  enterMusic(LibraryView::MusicRoot);
  libraryTitle = uiText("MUSIC", "MUSIQUE");
  if (media::active() && queueCollection == library::Collection::Music && playSource == PlaySource::Surprise) librarySelection = 1;
}

// MORE: the lists and the search, as MUSIC was before v0.72.
void openMusicMore() {
  enterMusic(LibraryView::MusicMore);
  libraryTitle = uiText("MORE", "PLUS");
  for (const char *label : {uiText("ON THE CARD", "SUR LA CARTE"), uiText("ALBUMS", "ALBUMS"), uiText("LIKED SONGS", "CHANSONS AIMEES"), uiText("SEARCH", "CHERCHER")}) {
    library::Item item; item.title = label; libraryItems.push_back(item);
  }
  if (media::active()) { library::Item item; item.title = uiText("NOW PLAYING", "EN LECTURE"); libraryItems.push_back(item); }
}

void openBooks() {
  libraryCollection = library::Collection::Books; libraryOffset = 0;
  os::setMediaOwner(os::Owner::Books);
  startMediaTasks();
  openLibraryList(LibraryView::Albums, uiText("BOOKS", "LIVRES"));
  library::requestAlbums(library::Collection::Books, 0);
}

void bumpHome(int direction) {
  homeBumpAt = millis(); if (!homeBumpAt) homeBumpAt = 1;
  homeBumpDirection = direction;
  playDeniedTone(); renderDirty = true;
}

void openHomeApp(int index) {
  library::forget();
  const AppId app = kHomeApps[index].id;
  if (app == AppId::Chat) screenMode = ScreenMode::Chat;
  else if (app == AppId::Music) openMusicRoot();
  else if (app == AppId::Books) openBooks();
  else if (app == AppId::Remote) screenMode = ScreenMode::Remote;
  else if (app == AppId::Timer) { timerTyped = 0; screenMode = ScreenMode::Timer; }
  else if (app == AppId::Alarm) { alarmTyped.clear(); alarmRow = 0; alarmColumn = AlarmColumn::Time; screenMode = ScreenMode::Alarm; }
  else if (app == AppId::Clock) {
    // The big clock on demand, as after two idle minutes: the first key brings HOME back.
    if (!idleClockAllowed()) { bumpHome(0); return; }
    setIdleClock(true); return;
  }
  else if (app == AppId::ScreenTime) screenMode = ScreenMode::ScreenTime;
  else if (app == AppId::Agenda) { loadMorningBrief(); agendaScroll = 0; screenMode = ScreenMode::Agenda; }
  else if (app == AppId::Stopwatch) screenMode = ScreenMode::Stopwatch;
  else if (app == AppId::Wifi) {
    // Wi-Fi is off while local mode is on, and joining a network would have nowhere to go.
    if (localOnlyMode) { homeNotice = uiText("TURN LOCAL OFF FIRST", "COUPER LOCAL D'ABORD"); homeNoticeAt = millis(); homeNoticeGood = false; bumpHome(0); return; }
    screenMode = ScreenMode::Networks; scanForNetworks();
  }
  else if (app == AppId::Volume) screenMode = ScreenMode::Volume;
  else if (app == AppId::Brightness) { brightnessOpenedAt = brightnessLevel; screenMode = ScreenMode::Brightness; }
  else if (app == AppId::Places) { placesRow = 0; placeNotice = ""; placeScanWanted = true; screenMode = ScreenMode::Places; }
  else if (app == AppId::Status) screenMode = ScreenMode::Status;
  else if (app == AppId::Language) screenMode = ScreenMode::Language;
  else if (app == AppId::Charging) screenMode = ScreenMode::ChargingConfirm;
  else if (app == AppId::Local) setLocalOnlyMode(!localOnlyMode);
  else if (app == AppId::Changelog) screenMode = ScreenMode::Changelog;
  else screenMode = ScreenMode::System;
  renderDirty = true;
}

// The device's settings: apps on HOME, each going back to it.
bool isSettingsScreen() {
  return screenMode == ScreenMode::Networks || screenMode == ScreenMode::NetworkPassword || screenMode == ScreenMode::Volume || screenMode == ScreenMode::Status ||
         screenMode == ScreenMode::Language || screenMode == ScreenMode::ChargingConfirm || screenMode == ScreenMode::Changelog ||
         screenMode == ScreenMode::Brightness || screenMode == ScreenMode::Places || screenMode == ScreenMode::PlacePick || screenMode == ScreenMode::PlaceName;
}

void leaveSettingsScreen() {
  if (screenMode == ScreenMode::NetworkPassword) { networkPassword = ""; screenMode = ScreenMode::Networks; return; }
  // Places go back one level: the name to where it came from, the list to PLACES.
  if (screenMode == ScreenMode::PlaceName) { placeSaveWaiting = false; screenMode = placeParent >= 0 ? ScreenMode::PlacePick : ScreenMode::Places; return; }
  if (screenMode == ScreenMode::PlacePick) { placeDeleteAsked = false; screenMode = ScreenMode::Places; return; }
  if (screenMode == ScreenMode::Brightness && brightnessLevel != brightnessOpenedAt) logBrightnessChange(brightnessOpenedAt, brightnessLevel);
  manualWifiMode = false; statusPage = 0; screenMode = ScreenMode::Home;
}

// One level back within HOME's apps. False when the screen is not one of them.
bool goBackFromApp() {
  if (screenMode == ScreenMode::Home) return true;
  if (screenMode == ScreenMode::KeyHelp) { screenMode = ScreenMode::Chat; return true; }
  if (screenMode == ScreenMode::Remote || screenMode == ScreenMode::System || isClockScreen()) { screenMode = ScreenMode::Home; return true; }
  // The overview's sound plays on if the kid leaves it: Enter on the screen stops it.
  if (screenMode == ScreenMode::Morning || screenMode == ScreenMode::Agenda) { screenMode = ScreenMode::Home; return true; }
  if (isSettingsScreen()) { leaveSettingsScreen(); return true; }
  if (screenMode == ScreenMode::LibrarySearch) { openMusicMore(); return true; }
  if (screenMode == ScreenMode::NowPlaying) {
    // Back to where the songs were chosen: MUSIC's two choices, or MORE's lists.
    if (queueCollection == library::Collection::Books) openBooks();
    else if (playSource == PlaySource::List) openMusicMore();
    else openMusicRoot();
    return true;
  }
  if (screenMode != ScreenMode::Library) return false;
  if (alarmSoundPick >= 0 && libraryView == LibraryView::CardAlbums) { closeAlarmSoundPicker(false, ""); return true; }
  if (libraryView == LibraryView::Tracks && tracksFromCardList) {
    openLibraryList(LibraryView::CardAlbums, uiText("ON THE CARD", "SUR LA CARTE")); library::requestCardAlbums(libraryCollection);
  } else if (libraryView == LibraryView::Tracks) {
    libraryOffset = 0; openLibraryList(LibraryView::Albums, libraryCollection == library::Collection::Books ? uiText("BOOKS", "LIVRES") : uiText("ALBUMS", "ALBUMS"));
    library::requestAlbums(libraryCollection, 0);
  } else if (libraryView == LibraryView::MusicRoot || libraryCollection == library::Collection::Books) screenMode = ScreenMode::Home;
  else if (libraryView == LibraryView::MusicMore) openMusicRoot();
  else openMusicMore();
  return true;
}

void startVibe(PlaySource source);
void openLibrarySelection() {
  if (libraryView == LibraryView::MusicRoot) {
    if (librarySelection == 0) startVibe(PlaySource::Liked);
    else if (librarySelection == 1) startVibe(PlaySource::Surprise);
    else openMusicMore();
    renderDirty = true; return;
  }
  if (libraryView == LibraryView::MusicMore) {
    if (librarySelection == 0) { libraryOffset = 0; openLibraryList(LibraryView::CardAlbums, uiText("ON THE CARD", "SUR LA CARTE")); library::requestCardAlbums(library::Collection::Music); }
    else if (librarySelection == 1) { radioOffWanted = false; libraryOffset = 0; openLibraryList(LibraryView::Albums, uiText("ALBUMS", "ALBUMS")); library::requestAlbums(library::Collection::Music, 0); }
    else if (librarySelection == 2) { radioOffWanted = false; openLibraryList(LibraryView::Liked, uiText("LIKED", "AIMEES")); library::requestLiked(); }
    else if (librarySelection == 3) { radioOffWanted = false; librarySearchText = ""; screenMode = ScreenMode::LibrarySearch; }
    else screenMode = ScreenMode::NowPlaying;
    renderDirty = true; return;
  }
  if (librarySelection >= static_cast<int>(libraryItems.size())) return;
  if (alarmSoundPick >= 0 && libraryView == LibraryView::CardAlbums && librarySelection == 0) { closeAlarmSoundPicker(true, ""); return; }
  if (alarmSoundPick >= 0 && libraryView == LibraryView::Tracks) {
    const library::Item &song = libraryItems[librarySelection];
    if (song.onCard) closeAlarmSoundPicker(true, libraryFolder + "/" + song.title + ".mp3");
    return;
  }
  if (libraryView == LibraryView::Albums || libraryView == LibraryView::CardAlbums) {
    const auto album = libraryItems[librarySelection];
    tracksFromCardList = libraryView == LibraryView::CardAlbums;
    openLibraryList(LibraryView::Tracks, album.title);
    libraryFolder = album.path;
    // A folder's song list doesn't fit beside the player, so opening one on the card stops what's playing.
    if (album.path.length()) { stopMediaNow(); library::requestCardTracks(album.path); } else library::requestTracks(album.id);
    return;
  }
  // A list becomes the play queue, so the next song follows on its own.
  stopMediaNow();
  playSource = PlaySource::List; vibeFromCard = false;
  // Moved, not copied: a long book's list twice over doesn't fit next to the player.
  queueIndex = librarySelection; queueFolder = libraryFolder; queueCollection = libraryCollection;
  playingOwner = os::mediaOwner();
  if (libraryItems[librarySelection].onCard) {
    // A chapter on the card needs no list beside the player: the next is found when wanted.
    const library::Item chosen = libraryItems[librarySelection];
    std::vector<library::Item>().swap(libraryItems);
    std::vector<library::Item>().swap(playQueue);
    playQueue.push_back(chosen);
    queueIndex = 0;
  } else {
    playQueue = std::move(libraryItems); std::vector<library::Item>().swap(libraryItems);
  }
  const auto *item = nowPlayingItem();
  startQueuedTrack(item->resumeMs / 1000);
  screenMode = ScreenMode::NowPlaying; renderDirty = true;
}

void savePlaceAtStart() {
  const auto *item = nowPlayingItem();
  if (item && item->onCard && queueCollection == library::Collection::Books) library::saveCardPlace(queueFolder, trackPath(*item), 0);
}

void moveQueue(int direction) {
  if (queueIndex >= 0 && queueIndex < static_cast<int>(playQueue.size()) && playQueue[queueIndex].onCard) {
    stopMediaNow();
    // The radio and chat's RAM stay with the player across the gap between chapters.
    mediaStarting = true;
    library::requestAdjacentTrack(queueFolder, playQueue[queueIndex].title, direction);
    adjacentWanted = true;
    return;
  }
  const int next = queueIndex + direction;
  if (next < 0 || next >= static_cast<int>(playQueue.size())) return;
  stopMediaNow();
  // The place moves with the chapter: a card book keeps one file, a server book one bookmark.
  if (queueCollection == library::Collection::Books && !playQueue[queueIndex].onCard) library::deleteBookmark(playQueue[queueIndex].id);
  queueIndex = next; startQueuedTrack(0); savePlaceAtStart(); renderDirty = true;
}

// What the kid thought of each song in PLAY LIKED and SURPRISE ME: utc_s,action,mode,song id,title - artist,
// with action like, unlike, skip or heard (played to the end). On the card (/supachat-music.csv) for the
// music workers to learn the kid's taste from later; nothing reads it yet.
void logTaste(const char *action, const library::Item &item) {
  if (playSource == PlaySource::List || item.onCard || item.id.isEmpty() || tasteLogPending.length() > 2048) return;
  String song = item.title + " - " + item.detail;
  song.replace(",", " "); song.replace("\n", " ");
  tasteLogPending += String(static_cast<long>(clockNowS())) + "," + action + "," + (playSource == PlaySource::Surprise ? "surprise" : "liked") + "," + item.id + "," + song + "\n";
  Serial.printf("VIBE %s %s %s\n", action, item.id.c_str(), item.title.c_str());
}

// Written when the card is free: streamed songs don't read it, card songs and card sync do.
void serviceTasteLog() {
  static uint32_t triedAt = 0;
  if (tasteLogPending.isEmpty() || !sdReady || library::cardSyncRunning() || millis() - triedAt < 5000) return;
  triedAt = millis();
  const auto *item = nowPlayingItem();
  if (media::active() && item && item->onCard) return;
  // No RAM for the file beside the stream: kept, and tried again next loop.
  File log = SD.open("/supachat-music.csv", FILE_APPEND);
  if (!log) return;
  log.print(tasteLogPending); log.close();
  tasteLogPending = "";
}

void shuffleSongs(std::vector<library::Item> &songs) {
  for (int index = static_cast<int>(songs.size()) - 1; index > 0; index--) std::swap(songs[index], songs[esp_random() % (index + 1)]);
}

// PLAY LIKED or SURPRISE ME: the songs are asked for, and play as soon as they come (takeVibeSongs).
// Choosing the one already playing just shows it.
void startVibe(PlaySource source) {
  if (media::active() && queueCollection == library::Collection::Music && playSource == source && nowPlayingItem()) {
    screenMode = ScreenMode::NowPlaying; renderDirty = true; return;
  }
  // A new mood ends the song playing: its list can't be fetched beside a stream (os.h's floor), and the
  // likes made during it go first.
  stopMediaNow();
  if (library::likesPending() && WiFi.status() == WL_CONNECTED) library::sendLikesNow(1500);
  radioOffWanted = false; vibeNotice = ""; vibeRefill = false;
  vibeWanted = source;
  std::vector<library::Item>().swap(libraryItems);
  if (source == PlaySource::Liked) library::requestLiked(library::kVibeBatch); else library::requestSurprise();
  renderDirty = true;
}

// PLAY LIKED away from the server: the owner's own songs on the card, in any order, rather than nothing
// (README, Design principles: off Wi-Fi is normal).
bool playOwnCardSongs() {
  const String folder = library::ownSongsFolder();
  if (!sdReady || folder.isEmpty()) return false;
  stopMediaNow();
  std::vector<library::Item>().swap(playQueue);
  library::Item first; first.onCard = true;
  playQueue.push_back(first);
  queueIndex = 0; queueFolder = folder; queueCollection = library::Collection::Music; playingOwner = os::mediaOwner();
  playSource = PlaySource::Liked; vibeFromCard = true; queueEnded = false;
  mediaStarting = true;
  library::requestAdjacentTrack(folder, "", library::kRandomTrack);
  adjacentWanted = true;
  screenMode = ScreenMode::NowPlaying; renderDirty = true;
  return true;
}

// The songs for PLAY LIKED (shuffled) or SURPRISE ME have come: they become the queue and the first plays.
// Surprise's next batch replaces a finished one. A choice left before its songs came is dropped.
void takeVibeSongs() {
  const bool refill = vibeRefill;
  const PlaySource source = refill ? playSource : vibeWanted;
  vibeWanted = PlaySource::List; vibeRefill = false;
  std::vector<library::Item> songs;
  songs.swap(libraryItems);
  if (refill) mediaStarting = false;
  else if (!(screenMode == ScreenMode::Library && libraryView == LibraryView::MusicRoot)) return;
  if (songs.empty()) {
    vibeNotice = source == PlaySource::Liked ? uiText("NO LIKED SONGS YET: TRY SURPRISE ME", "PAS ENCORE D'AIMÉES: SURPRENDS-MOI") : uiText("NO NEW SONGS FOUND", "RIEN DE NOUVEAU");
    return;
  }
  if (source == PlaySource::Liked) shuffleSongs(songs);
  stopMediaNow();
  std::vector<library::Item>().swap(playQueue);
  // Copied on this task: the queue is the screen's. Left on the library task's allocations it counted
  // against the media budget beside the stream, and a like then had no room for its socket (music-vibe).
  playQueue.reserve(songs.size());
  for (const auto &song : songs) if (song.id.length()) playQueue.push_back(song);
  std::vector<library::Item>().swap(songs);
  if (playQueue.empty()) { vibeNotice = failureText("OUT OF MEMORY"); renderDirty = true; return; }
  queueIndex = 0; queueFolder = ""; queueCollection = library::Collection::Music; queueEnded = false;
  if (!refill) playingOwner = os::mediaOwner();
  playSource = source; vibeFromCard = false; vibeNotice = "";
  startQueuedTrack(0);
  if (!refill) screenMode = ScreenMode::NowPlaying;
  renderDirty = true;
}

// The songs couldn't be had: PLAY LIKED falls back to the card, otherwise the reason shows.
void vibeFailed() {
  const bool refill = vibeRefill;
  const PlaySource source = refill ? playSource : vibeWanted;
  vibeWanted = PlaySource::List; vibeRefill = false;
  if (refill) {
    mediaStarting = false;
    // PLAY LIKED away from the server: the batch it has, shuffled again.
    if (source == PlaySource::Liked && !playQueue.empty()) { shuffleSongs(playQueue); queueIndex = 0; startQueuedTrack(0); renderDirty = true; return; }
  }
  if (!refill && !(screenMode == ScreenMode::Library && libraryView == LibraryView::MusicRoot)) return;
  if (source == PlaySource::Liked && playOwnCardSongs()) return;
  vibeNotice = failureText(library::failure());
  renderDirty = true;
}

bool checkableList() {
  return screenMode == ScreenMode::Library && libraryView == LibraryView::Tracks && tracksFromCardList &&
         libraryCollection == library::Collection::Music && alarmSoundPick < 0 && libraryFolder.startsWith("/music/");
}

// Music's next song, by its modes: shuffle picks any other song; past the end of the list, repeat-all starts
// over and otherwise it stops. Songs on the card come one at a time from the card (library), never a list.
void nextMusicSong() {
  if (queueIndex < 0 || queueIndex >= static_cast<int>(playQueue.size())) return;
  if (playQueue[queueIndex].onCard) { moveQueue(shuffleOn || (vibeFromCard && playSource == PlaySource::Liked) ? library::kRandomTrack : 1); return; }
  // Likes go to the server between two songs, while the stream's RAM is free (library::setLiked).
  if (playSource != PlaySource::List && library::likesPending() && WiFi.status() == WL_CONNECTED) { stopMediaNow(); library::sendLikesNow(1500); }
  // Surprise: the next new song, and a new batch after the last one.
  if (playSource == PlaySource::Surprise) {
    stopMediaNow();
    if (queueIndex + 1 < static_cast<int>(playQueue.size())) { queueIndex++; startQueuedTrack(0); }
    else { vibeRefill = true; mediaStarting = true; library::requestSurprise(); }
    renderDirty = true; return;
  }
  // Liked songs go round: after the last of the batch, another batch at random (the same songs, when there
  // are few). Without the server, the same batch shuffled again.
  if (playSource == PlaySource::Liked && !shuffleOn && queueIndex + 1 >= static_cast<int>(playQueue.size())) {
    stopMediaNow();
    vibeRefill = true; mediaStarting = true; library::requestLiked(library::kVibeBatch);
    renderDirty = true; return;
  }
  int next = queueIndex + 1;
  if (shuffleOn && playQueue.size() > 1) { do next = static_cast<int>(esp_random() % playQueue.size()); while (next == queueIndex); }
  else if (next >= static_cast<int>(playQueue.size())) {
    if (repeatMode != Repeat::All) { media::stop(); return; }
    next = 0;
  }
  stopMediaNow(); queueIndex = next; startQueuedTrack(0); renderDirty = true;
}

void savePlayModes() {
  preferences.begin("supachat", false);
  preferences.putBool("play_mix", shuffleOn); preferences.putUChar("play_rep", static_cast<uint8_t>(repeatMode));
  preferences.end();
}

// The modes' tag on the player, empty when both are off: "MIX RPT1" / "MEL REP1".
String playModesText() {
  if (queueCollection != library::Collection::Music) return "";
  String text = shuffleOn ? uiText("MIX", "MEL") : "";
  if (repeatMode != Repeat::Off) {
    if (text.length()) text += " ";
    text += repeatMode == Repeat::One ? uiText("RPT1", "REP1") : uiText("RPT", "REP");
  }
  return text;
}

// Which app the current screen belongs to; chat owns its own screens and the settings belong to no app.
os::Owner frontApp() {
  switch (screenMode) {
    case ScreenMode::Home: case ScreenMode::System: case ScreenMode::Remote:
    case ScreenMode::Networks: case ScreenMode::NetworkPassword: case ScreenMode::Volume: case ScreenMode::Status:
    case ScreenMode::Language: case ScreenMode::ChargingConfirm: case ScreenMode::Changelog:
    case ScreenMode::Brightness: case ScreenMode::Places: case ScreenMode::PlacePick: case ScreenMode::PlaceName:
    case ScreenMode::Timer: case ScreenMode::Alarm: case ScreenMode::ScreenTime: case ScreenMode::Stopwatch: case ScreenMode::Morning: case ScreenMode::Agenda: return os::Owner::Ui;
    case ScreenMode::Library: case ScreenMode::LibrarySearch: case ScreenMode::NowPlaying: return os::mediaOwner();
    default: return os::Owner::Chat;
  }
}

// Card sync: the owner's playlist onto the card, whenever it sits on Wi-Fi with no media app open and
// nothing playing. A pass a minute after boot, then every 5 minutes (10 after one that failed).
constexpr uint32_t kCardSyncFirstMs = 60000;
constexpr uint32_t kCardSyncEveryMs = 5 * 60000;  // one small request when nothing changed (the playlist's changed time)
constexpr uint32_t kCardSyncRetryMs = 10 * 60000;
constexpr uint32_t kCardSyncMoreMs = 20000;  // More songs or lyrics to get, or the connection was busy: chat's turn first.
uint32_t nextCardSyncAt = kCardSyncFirstMs;
bool cardSyncWasRunning = false;
int cardSyncNews = 0;
void serviceCardSync() {
  const bool running = library::cardSyncRunning();
  if (cardSyncWasRunning && !running) {
    char text[40]; library::cardSyncText(text, sizeof text);
    Serial.printf("CARDSYNC pass ended: %s\n", text);
    nextCardSyncAt = millis() + (strstr(text, "UP TO DATE") || strstr(text, "NO PLAYLIST") ? kCardSyncEveryMs
                                 : strstr(text, "GETTING") || strstr(text, "BUSY") ? kCardSyncMoreMs : kCardSyncRetryMs);
    const String names = library::takeCardSyncAddedNames();  // Before the count: it adds "+N" from it.
    const int added = library::takeCardSyncAdded();
    cardSyncNews += added;
    if (added > 0) postNotice(String(added == 1 ? uiText("New song on your card: ", "Nouvelle chanson sur ta carte : ") : uiText("New songs on your card: ", "Nouvelles chansons sur ta carte : ")) + names);
  }
  // Said on HOME once someone is there to read it, not under the idle clock; passes add up.
  if (cardSyncNews > 0 && screenMode == ScreenMode::Home && !idleClockShown && homeNotice.isEmpty()) {
    homeNotice = String(cardSyncNews) + (cardSyncNews == 1 ? uiText(" NEW SONG ON THE CARD", " NOUVELLE CHANSON") : uiText(" NEW SONGS ON THE CARD", " NOUVELLES CHANSONS"));
    homeNoticeAt = millis(); homeNoticeGood = true; renderDirty = true; cardSyncNews = 0;
  }
  cardSyncWasRunning = running;
  // Messages waiting to send come first: a pass ends early and the next waits until they're gone.
  bool messagesWaiting = false;
  if (stateMutex && xSemaphoreTake(stateMutex, 0) == pdTRUE) {
    for (const auto &entry : outboxEntries) messagesWaiting |= entry.state == outbox::State::Sending;
    xSemaphoreGive(stateMutex);
  }
  if (running && messagesWaiting) { library::stopCardSync(0); return; }
  if (messagesWaiting) return;
  const bool mediaBusy = frontApp() == os::mediaOwner() || media::active() || mediaStarting || mediaTasksWanted;
  if (running && (mediaBusy || chargingModeActive)) { library::stopCardSync(0); return; }
  if (running || mediaBusy || chargingModeActive || !sdReady || WiFi.status() != WL_CONNECTED || !library::configured()) return;
  if (static_cast<int32_t>(millis() - nextCardSyncAt) < 0) return;
  // Only when the connection broker has room: the pass's task and socket fit beside nothing else.
  if (os::secureHeld() || !os::secureFits()) return;  // Room for its task too, not just its connection.
  Serial.println("CARDSYNC pass starts");
  library::startCardSync();
  cardSyncWasRunning = true;
}

void serviceApps() {
  const os::Owner front = frontApp();
  for (const os::Owner app : {os::Owner::Music, os::Owner::Books}) {
    const bool playing = media::active() && playingOwner == app;
    os::setState(app, front == app ? os::AppState::Foreground : playing ? os::AppState::Background : os::AppState::Stopped);
  }
  if (initialSyncComplete) os::setState(os::Owner::Chat, front == os::Owner::Chat ? os::AppState::Foreground : os::AppState::Background);
  os::setState(os::Owner::Ui, front == os::Owner::Ui ? os::AppState::Foreground : os::AppState::Background);
  // A media app that went away gives its list back.
  if (screenMode == ScreenMode::Home && !libraryItems.empty()) { std::vector<library::Item>().swap(libraryItems); renderDirty = true; }
  // And with nothing playing, the tasks too: their stacks are chat's room for a connection.
  if (front != os::mediaOwner() && !media::active() && !mediaStarting) {
    media::end(); library::end(); mediaTasksWanted = false; os::holdSecure(false); clearLyrics();
    os::reconcile(os::Owner::Music); os::reconcile(os::Owner::Books);
  } else if (mediaTasksWanted && !os::secureHeld() && !library::cardSyncRunning()) {
    if (!library::begin() || !media::begin()) os::recordFault(os::mediaOwner(), "no RAM to start");
    mediaTasksWanted = false;
  }
  serviceCardSync();
  char notice[64];
  if (os::takeFaultNotice(notice, sizeof(notice))) { homeNotice = notice; homeNoticeAt = millis(); homeNoticeGood = false; renderDirty = true; }
  if (homeNotice.length() && millis() - homeNoticeAt > 10000) { homeNotice = ""; homeNoticeGood = false; renderDirty = true; }
}

void serviceMedia() {
  serviceApps();
  // Likes made while a song played go once nothing streams (between songs nextMusicSong sends them itself).
  static uint32_t likesSentAt = 0;
  if (!media::active() && !mediaStarting && library::likesPending() && WiFi.status() == WL_CONNECTED && millis() - likesSentAt > 10000) {
    likesSentAt = millis(); library::sendLikes();
  }
  serviceSchoolNight();
  serviceSleepTimer();
  if (radioOffWanted) {
    // Choosing the next chapter or book needs the same room as the last one had: chat stays out until he leaves.
    const bool inListeningApp = screenMode == ScreenMode::Library || screenMode == ScreenMode::LibrarySearch || screenMode == ScreenMode::NowPlaying;
    if (media::active() || mediaStarting || adjacentWanted || inListeningApp) lastCardMediaAt = millis();
    else if (millis() - lastCardMediaAt > kRadioBackAfterMs) radioOffWanted = false;
  }
  if (alarmSong != AlarmSong::None) { serviceAlarmSong(); if (alarmSong == AlarmSong::Starting || alarmSong == AlarmSong::Playing) return; }
  if (morningAudio != MorningAudio::None) { serviceMorningAudio(); if (morningAudio != MorningAudio::None) return; }
  const bool listHadItems = !libraryItems.empty();
  const bool vibePending = vibeWanted != PlaySource::List || vibeRefill;
  if (vibePending && library::status() == library::Status::Failed) vibeFailed();
  const bool listCame = library::takeItems(libraryItems);
  if (listCame && vibePending) takeVibeSongs();
  else if (listCame) {
    // The alarm sounds are on the card for the alarm, not music: MORE's card list leaves them out.
    if (alarmSoundPick < 0 && libraryView == LibraryView::CardAlbums && libraryCollection == library::Collection::Music)
      for (auto item = libraryItems.begin(); item != libraryItems.end(); ++item)
        if (library::isRingtonesFolder(item->title)) { libraryItems.erase(item); break; }
    // Choosing an alarm's song: the beeps come first.
    if (alarmSoundPick >= 0 && libraryView == LibraryView::CardAlbums) {
      // Choosing an alarm's sound: the beeps, the shared ringtones, the owner's songs (named for what they
      // are, not after the owner: Andrew saw "Andrew", Jay 2026-11-21), then any other folder.
      std::vector<library::Item> front;
      library::Item beeps; beeps.title = uiText("BEEPS (NO SONG)", "BIPS (SANS CHANSON)");
      front.push_back(beeps);
      for (const bool ringtones : {true, false})
        for (auto item = libraryItems.begin(); item != libraryItems.end(); ++item)
          if (ringtones ? library::isRingtonesFolder(item->title) : library::isOwnSongsFolder(item->title)) {
            item->title = ringtones ? uiText("RINGTONES", "SONNERIES") : uiText("SONGS", "CHANSONS");
            front.push_back(*item); libraryItems.erase(item); break;
          }
      libraryItems.insert(libraryItems.begin(), front.begin(), front.end());
    }
    // A list growing (the server's albums joining the card's) keeps the selection in place.
    if (!listHadItems) librarySelection = 0;
    else if (librarySelection >= static_cast<int>(libraryItems.size())) librarySelection = 0;
    // A book reopens on the chapter holding its saved place.
    for (int index = 0; index < static_cast<int>(libraryItems.size()); index++) if (libraryItems[index].resumeMs) librarySelection = index;
    renderDirty = true;
  }
  static library::Status lastStatus = library::Status::Idle;
  if (library::status() != lastStatus) { lastStatus = library::status(); renderDirty = true; }
  library::Item adjacent;
  bool adjacentFound = false;
  if (adjacentWanted && library::takeAdjacentTrack(adjacent, adjacentFound)) {
    adjacentWanted = false;
    if (adjacentFound) {
      playQueue[queueIndex] = adjacent;
      wrapRequested = false;
      startQueuedTrack(0); savePlaceAtStart();
    } else if (queueCollection == library::Collection::Music && (!queueEnded || repeatMode == Repeat::All) && !wrapRequested) {
      // Past the last song on the card: from the first again, when it ended with repeat-all on, or when Right
      // asked for a next song (it had already stopped the one playing, which left the player stopped).
      wrapRequested = true;
      library::requestAdjacentTrack(queueFolder, "", 1);
      adjacentWanted = true;
      renderDirty = true;
      return;
    } else if (queueEnded && queueCollection == library::Collection::Books) {
      library::clearCardPlace(queueFolder);  // The last chapter ended: the book is finished.
    }
    if (!adjacentFound) mediaStarting = false;
    queueEnded = false;
    renderDirty = true;
  }
  const auto state = media::state();
  static media::State lastState = media::State::Idle;
  if (state != lastState) { lastState = state; renderDirty = true; }
  // PLAY LIKED and SURPRISE ME go on past a song that won't play (the reason shows for 3 s), three in a
  // row at most: a kid choosing a mood shouldn't be left on an error.
  static uint32_t failedSince = 0;
  static uint8_t failedInRow = 0;
  if (state == media::State::Playing) failedInRow = 0;
  if (state == media::State::Failed && playSource != PlaySource::List && queueCollection == library::Collection::Music && !vibeRefill) {
    if (!failedSince) failedSince = millis() | 1;
    else if (millis() - failedSince > 3000 && failedInRow < 3) {
      failedSince = 0; failedInRow++;
      if (const auto *item = nowPlayingItem()) Serial.printf("VIBE unplayable %s %s\n", item->id.c_str(), media::failure());
      media::stop(); nextMusicSong(); return;
    }
  } else failedSince = 0;
  if (state == media::State::Ended && !adjacentWanted) {
    const auto *item = nowPlayingItem();
    if (item && queueCollection == library::Collection::Music) {
      media::stop();
      logTaste("heard", *item);
      if (repeatMode == Repeat::One && playSource != PlaySource::Surprise) { startQueuedTrack(0); return; }
      queueEnded = item->onCard;
      nextMusicSong();
      return;
    }
    if (item && item->onCard) { queueEnded = true; media::stop(); moveQueue(1); }
    else if (queueIndex + 1 < static_cast<int>(playQueue.size())) moveQueue(1);
    else {
      if (item && queueCollection == library::Collection::Books) {
        if (item->onCard) library::clearCardPlace(queueFolder); else library::deleteBookmark(item->id);
      }
      media::stop();
    }
    return;
  }
  if (state != media::State::Playing) return;
  if (screenMode == ScreenMode::NowPlaying && millis() - lastMediaRenderAt >= 1000) { lastMediaRenderAt = millis(); renderDirty = true; }
  if (screenMode == ScreenMode::NowPlaying && lyricsWanted && !lyricLines.empty() && currentLyric(media::positionMs()) != lyricShown) renderDirty = true;
  const auto *item = nowPlayingItem();
  if (item && queueCollection == library::Collection::Books && millis() - lastBookmarkAt >= kBookmarkEveryMs) {
    lastBookmarkAt = millis(); savePlace();
  }
}

// Keys for HOME and its apps, plus the back key from chat and the menu.
bool handleAppKeys(const Keyboard_Class::KeysState &keys, bool goUp, bool goDown, bool goLeft, bool goRight) {
  const bool escape = physicalKeyAt(0, 0) && (screenMode == ScreenMode::Chat || screenMode == ScreenMode::LibrarySearch || screenMode == ScreenMode::NetworkPassword || screenMode == ScreenMode::PlaceName ? keys.fn : true);
  if (escape && screenMode == ScreenMode::KeyHelp) { screenMode = ScreenMode::Chat; playNextTone(); renderDirty = true; return true; }
  if (escape && (screenMode == ScreenMode::Chat || screenMode == ScreenMode::Menu)) { screenMode = ScreenMode::Home; playNextTone(); renderDirty = true; return true; }
  if (escape && isSettingsScreen()) { leaveSettingsScreen(); playNextTone(); renderDirty = true; return true; }
  const bool ownScreen = screenMode == ScreenMode::Home || screenMode == ScreenMode::Library || screenMode == ScreenMode::LibrarySearch ||
                         screenMode == ScreenMode::NowPlaying || screenMode == ScreenMode::Remote || screenMode == ScreenMode::System || isClockScreen() ||
                         screenMode == ScreenMode::Morning || screenMode == ScreenMode::Agenda;
  if (!ownScreen) return false;
  if (escape) { goBackFromApp(); playNextTone(); renderDirty = true; return true; }
  if (screenMode == ScreenMode::Morning || screenMode == ScreenMode::Agenda) { if (handleMorningKeys(keys, goUp, goDown, goLeft, goRight)) playNextTone(); return true; }
  if (isClockScreen()) { if (handleClockKeys(keys, goUp, goDown, goLeft, goRight)) playNextTone(); renderDirty = true; return true; }
  if (screenMode == ScreenMode::Home) {
    const int page = homeSelection / kHomeAppsPerPage; const int slot = homeSelection % kHomeAppsPerPage;
    const bool onLeft = slot % 2 == 0;
    const int before = homeSelection;
    if (goUp || goDown) homeSelection = page * kHomeAppsPerPage + (slot + 2) % kHomeAppsPerPage;
    else if (goLeft && onLeft) {
      if (page == 0) { bumpHome(-1); return true; }
      homeSelection = (page - 1) * kHomeAppsPerPage + slot + 1;
    } else if (goRight && !onLeft) {
      if (page + 1 == kHomePageCount) { bumpHome(1); return true; }
      homeSelection = std::min((page + 1) * kHomeAppsPerPage + slot - 1, kHomeAppCount - 1);  // onto a short page: its last tile
    } else if (goLeft || goRight) homeSelection += onLeft ? 1 : -1;
    if (homeSelection >= kHomeAppCount) { homeSelection = before; bumpHome(goRight ? 1 : 0); return true; }
    if (goUp || goDown || goLeft || goRight) {}
    else if (keys.enter) { openHomeApp(homeSelection); if (homeBumpAt) return true; }
    else {
      for (const auto character : keys.word) {
        if (character >= '1' && character < '1' + kHomeAppsPerPage && page * kHomeAppsPerPage + (character - '1') < kHomeAppCount) { homeSelection = page * kHomeAppsPerPage + (character - '1'); openHomeApp(homeSelection); if (homeBumpAt) return true; }
        else if (character == '0') screenMode = ScreenMode::System;
      }
    }
    playNextTone(); renderDirty = true; return true;
  }
  if (screenMode == ScreenMode::Remote) {
    // Driving keys (arrows, A, D held; 1-5 and Space pressed) are read by serviceRemote from the key matrix:
    // isChange() only sees the number of keys change, so a key pressed as another is let go never comes here.
    if (remoteCar.view(millis()) == remote::View::Choosing) {
      if (goUp || goDown) { remoteCar.moveSelection(goUp ? -1 : 1); playNextTone(); }
      else if (keys.enter) { remoteCar.takeSelection(); playNextTone(); }
    }
    renderDirty = true; return true;
  }
  if (screenMode == ScreenMode::System) {
    if (goLeft || keys.enter) { screenMode = ScreenMode::Home; playNextTone(); renderDirty = true; }
    return true;
  }
  if (screenMode == ScreenMode::Library) {
    const int count = libraryView == LibraryView::MusicRoot ? kVibeChoices : static_cast<int>(libraryItems.size());
    // MUSIC: Right goes to what is playing.
    if (libraryView == LibraryView::MusicRoot && goRight) {
      if (media::active() && queueCollection == library::Collection::Music && nowPlayingItem()) { screenMode = ScreenMode::NowPlaying; playNextTone(); }
      else playDeniedTone();
      renderDirty = true; return true;
    }
    if (goUp || goDown) librarySelectedAt = millis();
    if (goUp && count) librarySelection = (librarySelection + count - 1) % count;
    else if (goDown && count) librarySelection = (librarySelection + 1) % count;
    else if (keys.enter) openLibrarySelection();
    else if (checkableList() && (goLeft || goRight)) {
      // Right puts the song on the folder's play list, Left takes it off; G0 (or the ` key) goes back.
      if (librarySelection < count && libraryItems[librarySelection].checked != goRight) {
        libraryItems[librarySelection].checked = goRight;
        library::setChecked(libraryFolder, libraryItems[librarySelection].title, goRight);
      }
    }
    else if (libraryView == LibraryView::Albums && goRight && count == library::kPageSize) {
      libraryOffset += library::kPageSize; libraryItems.clear(); library::requestAlbums(libraryCollection, libraryOffset);
    } else if (libraryView == LibraryView::Albums && goLeft && libraryOffset > 0) {
      libraryOffset = std::max(0, libraryOffset - library::kPageSize); libraryItems.clear(); library::requestAlbums(libraryCollection, libraryOffset);
    } else if (goLeft) goBackFromApp();
    playNextTone(); renderDirty = true; return true;
  }
  if (screenMode == ScreenMode::LibrarySearch) {
    if (keys.enter) {
      if (librarySearchText.length()) { openLibraryList(LibraryView::SearchResults, librarySearchText); library::requestSearch(librarySearchText, 0); }
    } else if (keys.del) removeLastUtf8Character(librarySearchText);
    else {
      if (keys.space) librarySearchText += ' ';
      for (const auto character : keys.word) if (character >= 0x20 && character <= 0x7e && librarySearchText.length() < 40) librarySearchText += character;
    }
    playNextTone(); renderDirty = true; return true;
  }
  // Now playing. Music keeps going after leaving this screen; S stops it.
  // Delete asked: Enter confirms, any other key cancels.
  if (deleteAsked) {
    deleteAsked = false;
    const auto *item = nowPlayingItem();
    if (keys.enter && item && item->onCard) {
      const String title = item->title;
      stopMediaNow();
      library::deleteTrack(queueFolder, title);
      Serial.printf("PLAYER deleted %s\n", title.c_str());
      queueEnded = false;
      nextMusicSong();
    }
    playNextTone(); renderDirty = true; return true;
  }
  const bool surprise = playSource == PlaySource::Surprise && queueCollection == library::Collection::Music;
  if (keys.enter && surprise && queueIndex >= 0) {
    // Surprise: Enter likes the song (again: takes it back). It goes to the kid's liked songs on the server.
    auto &item = playQueue[queueIndex];
    item.liked = !item.liked; library::setLiked(item.id, item.liked);
    logTaste(item.liked ? "like" : "unlike", item);
  } else if (keys.enter || keys.space) {
    const bool resuming = media::state() == media::State::Paused;
    media::togglePause();
    savePlace();
    if (resuming) armBedtimeSleep();
  } else if (goUp && mediaLevel < kMediaSteps) { mediaLevel++; saveVolume(); }
  else if (goDown && mediaLevel > 0) { mediaLevel--; saveVolume(); }
  else if (goLeft || goRight) {
    if (queueCollection == library::Collection::Books) {
      const uint32_t position = media::positionSeconds();
      const uint32_t target = goRight ? position + kBookSkipSeconds : (position > kBookSkipSeconds ? position - kBookSkipSeconds : 0);
      stopMediaNow(); startQueuedTrack(target);
    } else if (goRight) { if (const auto *item = nowPlayingItem()) logTaste("skip", *item); nextMusicSong(); }
    else moveQueue(-1);
  } else {
    for (const auto character : keys.word) {
      if (character == 's' || character == 'S') { stopMediaNow(); goBackFromApp(); }
      else if ((character == 't' || character == 'T') && media::active()) {
        // 15, 30, 45, 60 minutes, then off.
        sleepTimer.set(millis(), sleepTimer.nextStepMs(millis()));
        applyVolumes();
      }
      // Each key is the first letter of the word its hint shows: L LYRICS / P PAROLES, F FAVOURITE / A AIME.
      else if (tolower(character) == (frenchUi ? 'e' : 'd') && queueCollection == library::Collection::Music && queueIndex >= 0 && playQueue[queueIndex].onCard) deleteAsked = true;
      else if (tolower(character) == 'm' && queueCollection == library::Collection::Music) { shuffleOn = !shuffleOn; savePlayModes(); }
      else if (tolower(character) == 'r' && queueCollection == library::Collection::Music) {
        repeatMode = repeatMode == Repeat::Off ? Repeat::All : repeatMode == Repeat::All ? Repeat::One : Repeat::Off;
        savePlayModes();
      }
      else if (tolower(character) == (frenchUi ? 'p' : 'l') && queueCollection == library::Collection::Music) {
        if (lyricLines.empty() && !lyricsWanted) bumpHome(0);  // This song has no timed lyrics: nothing to turn on.
        else { lyricsWanted = !lyricsWanted; preferences.begin("supachat", false); preferences.putBool("lyrics", lyricsWanted); preferences.end(); }
      }
      else if (tolower(character) == (frenchUi ? 'a' : 'f') && queueIndex >= 0 && queueCollection == library::Collection::Music) {
        auto &item = playQueue[queueIndex];
        if (!item.onCard) { item.liked = !item.liked; library::setLiked(item.id, item.liked); logTaste(item.liked ? "like" : "unlike", item); }
      }
    }
  }
  renderDirty = true; return true;
}

void handleKeyboard() {
  if (inputQuarantined) {
    if (!M5Cardputer.Keyboard.isPressed() && !M5Cardputer.Keyboard.isChange() &&
        !M5Cardputer.BtnA.isPressed() && !M5Cardputer.BtnA.wasClicked()) inputQuarantined = false;
    return;
  }
  if (!M5Cardputer.Keyboard.isChange() || !M5Cardputer.Keyboard.isPressed()) return;
  lastUserInputAt = millis();
  const auto keys = M5Cardputer.Keyboard.keysState();
  // A ringing alert takes every key, and none for its first second, so typing that was under way can't stop it.
  if (ringingNow() != Ringing::None) { if (clockapps::reached(millis(), ringKeysFrom)) dismissRinging(keys.enter); return; }
  // The first key only brings back the screen under the big clock.
  if (idleClockShown) { setIdleClock(false); return; }
  bool jPressed = physicalKeyAt(8, 2);
  for (const auto character : keys.word) jPressed |= character == 'j' || character == 'J';
  if (keys.fn && jPressed) { setReadingMode(!readingMode); playNextTone(); renderDirty = true; return; }
  if (screenMode == ScreenMode::Charging && chargingDimmed) {
    chargingDimmed = false;
    M5Cardputer.Display.setBrightness(kChargeBrightness);
    renderDirty = true;
    return;
  }
  // Shift+/ is '?', Shift+. is '>', etc. Shifted punctuation remains text;
  // only Fn selects the arrow layer while a text field is active.
  // Text-entry screens prioritize punctuation and require Fn for arrows. On
  // navigation screens, the coloured arrows are primary and need no Fn.
  const bool textEntryScreen = screenMode == ScreenMode::Chat || screenMode == ScreenMode::NetworkPassword || screenMode == ScreenMode::LibrarySearch || screenMode == ScreenMode::PlaceName;
  const bool otherModifier = keys.shift || keys.ctrl || keys.alt || keys.opt;
  // Text entry requires Fn to select the physical arrow layer. Navigation
  // screens treat those physical positions as arrows with or without Fn.
  const bool navigationChord = !otherModifier && (textEntryScreen ? keys.fn : !keys.fn);
  const bool goUp = navigationChord && navUp();
  const bool goDown = navigationChord && navDown();
  const bool goLeft = navigationChord && navLeft();
  const bool goRight = navigationChord && navRight();
  if (handleAppKeys(keys, goUp, goDown, goLeft, goRight)) return;
  if (screenMode == ScreenMode::Menu) {
    if (goUp) { menuSelection = (menuSelection + kMenuItemCount - 1) % kMenuItemCount; playNextTone(); }
    else if (goDown) { menuSelection = (menuSelection + 1) % kMenuItemCount; playNextTone(); }
    else if (goLeft) { screenMode = ScreenMode::Chat; playNextTone(); }
    else if (keys.enter) { openSelectedMenuItem(); playNextTone(); }
    renderDirty = true; return;
  }
  if (screenMode == ScreenMode::ChargingConfirm) {
    if (goLeft) { leaveSettingsScreen(); playNextTone(); }
    else if (keys.enter) enterChargingMode();
    renderDirty = true; return;
  }
  if (screenMode == ScreenMode::Charging) {
    if (goLeft) exitChargingMode();
    else if (keys.enter) {
      chargingDimmed = true;
      M5Cardputer.Display.setBrightness(kChargeDimBrightness);
    }
    return;
  }
  if (screenMode == ScreenMode::FoxFinding) {
    if (goLeft) { stopFoxFinding(); screenMode = ScreenMode::Menu; playNextTone(); }
    else if ((foxState == FoxState::Idle || foxState == FoxState::Selecting) && goUp && foxPeerSelection > 0) { foxPeerSelection--; playNextTone(); }
    else if ((foxState == FoxState::Idle || foxState == FoxState::Selecting) && goDown && foxPeerSelection + 1 < static_cast<int>(foxPeerCount)) { foxPeerSelection++; playNextTone(); }
    else if ((foxState == FoxState::Idle || foxState == FoxState::Selecting) && keys.enter && foxPackInviteSession && millis() - foxPackInviteAt <= supachat::fox::kPeerFreshMs) { joinPackHunt(); playNextTone(); }
    else if ((foxState == FoxState::Idle || foxState == FoxState::Selecting) && keys.enter && foxPeerCount) { beginFoxFinding(); playNextTone(); }
    renderDirty = true; return;
  }
  if (screenMode == ScreenMode::Rooms) {
    if (goUp && roomSelection > 0) roomSelection--;
    else if (goDown && roomSelection + 1 < roomCount()) roomSelection++;
    else if (goLeft) screenMode = ScreenMode::Menu;
    else if ((goRight || keys.enter) && roomCount() > 0) { selectRoom(roomSelection); screenMode=ScreenMode::Chat; }
    playNextTone(); renderDirty=true; return;
  }
  if (screenMode == ScreenMode::Brightness) {
    if (goLeft || goRight) {
      if (goLeft ? brightnessLevel > 0 : brightnessLevel + 1 < kBrightnessLevels) {
        brightnessLevel += goLeft ? -1 : 1; M5Cardputer.Display.setBrightness(userBrightness()); saveVolume(); playNextTone();
      } else playDeniedTone();
    } else if (keys.enter) { leaveSettingsScreen(); playNextTone(); }
    renderDirty = true; return;
  }
  if (screenMode == ScreenMode::Places) {
    if (goUp || goDown) { const int row = goUp ? 0 : 1; if (row == placesRow) playDeniedTone(); else { placesRow = row; playNextTone(); } }
    else if (keys.enter || goRight) {
      placeNotice = "";
      if (placesRow == 0) { placeParent = -1; placeName = ""; askPlaceScan(); screenMode = ScreenMode::PlaceName; playNextTone(); }
      else if (!placePickCount()) { setPlaceNotice(uiText("NO PLACES YET: SAVE ONE FIRST", "AUCUN LIEU: ENREGISTRES-EN UN"), false); playDeniedTone(); }
      else { placePickRow = 0; placeDeleteAsked = false; screenMode = ScreenMode::PlacePick; playNextTone(); }
    } else if (goLeft) { leaveSettingsScreen(); playNextTone(); }
    renderDirty = true; return;
  }
  if (screenMode == ScreenMode::PlacePick) {
    const int count = placePickCount();
    if (placeDeleteAsked) {
      placeDeleteAsked = false;
      if (keys.enter) {
        const int slot = placePickSlot(placePickRow);
        const String name = slot >= 0 ? String(placeList[slot].name) : String();
        deletePlace(slot);
        setPlaceNotice(String(uiText("DELETED: ", "EFFACE: ")) + name, true);
        if (!placePickCount()) screenMode = ScreenMode::Places;
      }
      playNextTone(); renderDirty = true; return;
    }
    if (goUp) { if (placePickRow > 0) { placePickRow--; playNextTone(); } else playDeniedTone(); }
    else if (goDown) { if (placePickRow + 1 < count) { placePickRow++; playNextTone(); } else playDeniedTone(); }
    else if (keys.del && count) { placeDeleteAsked = true; placeNotice = ""; playNextTone(); }
    else if ((keys.enter || goRight) && count) {
      const int slot = placePickSlot(placePickRow);
      if (placeList[slot].parent >= 0) { setPlaceNotice(uiText("CHOOSE A PLACE, NOT A PART", "CHOISIS UN LIEU, PAS UNE PARTIE"), false); playDeniedTone(); }
      else { placeNotice = ""; placeParent = slot; placeName = ""; askPlaceScan(); screenMode = ScreenMode::PlaceName; playNextTone(); }
    } else if (goLeft) { leaveSettingsScreen(); playNextTone(); }
    renderDirty = true; return;
  }
  if (screenMode == ScreenMode::PlaceName) {
    if (goLeft) { leaveSettingsScreen(); playNextTone(); renderDirty = true; return; }
    playNextTone();
    if (keys.enter) {
      String name = placeName; name.trim();
      if (name.isEmpty()) { setPlaceNotice(uiText("TYPE A NAME FIRST", "TAPE UN NOM D'ABORD"), false); playDeniedTone(); }
      else if (places::nameTaken(placeList, name.c_str(), placeParent)) { setPlaceNotice(uiText("THAT NAME IS USED", "CE NOM EST DEJA PRIS"), false); playDeniedTone(); }
      else if (placeScanSeq != placeScanAskedSeq) savePlaceNow();
      else { placeSaveWaiting = true; setPlaceNotice(uiText("SAVING WHEN THE SCAN ENDS", "JE GARDE APRES LE SCAN"), true); }
      renderDirty = true; return;
    }
    if (keys.del) { if (!frenchUi || !frenchTypist.cancel()) removeLastUtf8Character(placeName); renderDirty = true; return; }
    if (frenchUi) { typeFrenchKeys(keys, placeName, places::kNameLetters); renderDirty = true; return; }
    if (keys.space) appendKeyboardText(placeName, " ", places::kNameLetters, false);
    for (const auto character : keys.word)
      if (character >= 0x20 && character <= 0x7e) { const char text[] = {character, '\0'}; appendKeyboardText(placeName, text, places::kNameLetters, false); }
    renderDirty = true; return;
  }
  if (screenMode == ScreenMode::Volume) {
    uint8_t &level = volumeRow == 0 ? alarmLevel : volumeRow == 1 ? systemLevel : mediaLevel;
    const uint8_t lowest = volumeRow == 0 ? kAlarmFloorLevel : 0, highest = volumeRow == 2 ? kMediaSteps : 4;
    if (goUp) { if (volumeRow > 0) { volumeRow--; playNextTone(); } else playDeniedTone(); }
    else if (goDown) { if (volumeRow < 2) { volumeRow++; playNextTone(); } else playDeniedTone(); }
    else if (goLeft || goRight) {
      if (goLeft ? level > lowest : level < highest) { level += goLeft ? -1 : 1; saveVolume(); playVolumeSample(volumeRow); }
      else playDeniedTone();
    }
    else if (keys.enter) { leaveSettingsScreen(); playNextTone(); }
    renderDirty = true; return;
  }
  if (screenMode == ScreenMode::VoiceMessages || screenMode == ScreenMode::Walkie) {
    if (screenMode == ScreenMode::VoiceMessages && goUp && voiceInboxSelection > 0) { voiceInboxSelection--; playNextTone(); }
    else if (screenMode == ScreenMode::VoiceMessages && goDown) { const auto inbox = voiceInbox(); if (voiceInboxSelection + 1 < static_cast<int>(inbox.size())) voiceInboxSelection++; playNextTone(); }
    else if (screenMode == ScreenMode::VoiceMessages && keys.enter && !voiceRecording) playSelectedVoiceMessage();
    renderDirty = true; return;
  }
  if (screenMode == ScreenMode::Networks) {
    if (goUp && networkSelection > 0) { networkSelection--; playNextTone(); }
    else if (goDown && networkSelection + 1 < static_cast<int>(scannedNetworks.size())) { networkSelection++; playNextTone(); }
    else if (goLeft) { leaveSettingsScreen(); playNextTone(); }
    else if (goRight || keys.enter) { selectNetwork(); playNextTone(); }
    renderDirty = true; return;
  }
  if (screenMode == ScreenMode::NetworkPassword) {
    if (goLeft) { leaveSettingsScreen(); playNextTone(); renderDirty = true; return; }
    playNextTone();
    // A password types exactly what the keycaps show, in both languages: it is copied from a card.
    if (keys.enter) { joinSelectedNetwork(); return; }
    if (keys.del) removeLastUtf8Character(networkPassword);
    if (keys.space) appendKeyboardText(networkPassword, " ", 63, true);
    for (const auto character : keys.word)
      if (character >= 0x20 && character <= 0x7e) { const char text[] = {character, '\0'}; appendKeyboardText(networkPassword, text, 63, true); }
    renderDirty = true; return;
  }
  if (screenMode == ScreenMode::Language) {
    if (goLeft || goRight) {
      if (languageOverride == "auto") languageOverride = goRight ? "en" : "fr";
      else if (languageOverride == "en") languageOverride = goRight ? "fr" : "auto";
      else languageOverride = goRight ? "auto" : "en";
      saveLanguageOverride(); playNextTone();
    } else if (keys.enter) { leaveSettingsScreen(); playNextTone(); }
    renderDirty = true; return;
  }
  if (screenMode == ScreenMode::Status) {
    if (goLeft || goRight) { statusPage = (statusPage + (goRight ? 1 : 2)) % 3; playNextTone(); }
    else if (keys.enter) { leaveSettingsScreen(); playNextTone(); }
    renderDirty = true; return;
  }
  if (screenMode == ScreenMode::Changelog) {
    const auto &entry = kSupaChatChangelog[changelogSelection];
    if (goUp && changelogLineOffset > 0) { changelogLineOffset--; playNextTone(); }
    else if (goDown && changelogLineOffset + 4 < entry.lineCount) { changelogLineOffset++; playNextTone(); }
    else if (goLeft && changelogSelection > 0) { changelogSelection--; changelogLineOffset = 0; playNextTone(); }
    else if (goRight && changelogSelection + 1 < kSupaChatChangelogCount) { changelogSelection++; changelogLineOffset = 0; playNextTone(); }
    else if (keys.enter) { leaveSettingsScreen(); playNextTone(); }
    renderDirty = true; return;
  }
  // The French keys' page, opened by Tab in chat: arrows page through it, and every exit is back to chat.
  if (screenMode == ScreenMode::KeyHelp) {
    const int pages = keyHelpPageCount();
    if (goUp || goLeft) { if (keyHelpPage > 0) { keyHelpPage--; playNextTone(); } else playDeniedTone(); }
    else if (goDown || goRight) { if (keyHelpPage + 1 < pages) { keyHelpPage++; playNextTone(); } else playDeniedTone(); }
    else if (keys.enter || keys.tab) { screenMode = ScreenMode::Chat; playNextTone(); }
    renderDirty = true; return;
  }
  if (screenMode == ScreenMode::EmojiRecipes) {
    if (goUp && emojiRecipeSelection > 0) emojiRecipeSelection--;
    else if (goDown && emojiRecipeSelection + 1 < kEmojiRecipeCount) emojiRecipeSelection++;
    else if (goLeft || keys.enter) screenMode = ScreenMode::Menu;
    playNextTone(); renderDirty=true; return;
  }
  if (screenMode != ScreenMode::Chat) {
    if (goLeft || keys.enter) { screenMode = ScreenMode::Menu; playNextTone(); renderDirty = true; }
    return;
  }
  if (goUp) {
    xSemaphoreTake(stateMutex, portMAX_DELAY);
    const size_t maximum = messages.size();
    historyOffset = std::min(maximum, historyOffset + 1);
    xSemaphoreGive(stateMutex); playNextTone(); renderDirty = true; return;
  }
  if (goDown) { if (historyOffset > 0) historyOffset--; playNextTone(); renderDirty = true; return; }
  if (goLeft) { switchRoom(-1); playNextTone(); return; }
  if (goRight) { switchRoom(1); playNextTone(); return; }
  playNextTone();
  if (keys.enter) {
    if (draft.isEmpty() && historyOffset > 0) {
      xSemaphoreTake(stateMutex, portMAX_DELAY); const int selected=static_cast<int>(messages.size())-static_cast<int>(historyOffset);
      String retryId;
      if (selected >= 0 && messages[selected].authorId == kDeviceId && messages[selected].state == "failed") retryId = messages[selected].clientId;
      else if(selected>=0){replyToMessageId=messages[selected].id; replyToAuthor=messages[selected].authorName; replyToBody=messages[selected].body; historyOffset=0;}
      xSemaphoreGive(stateMutex);
      if (retryId.length()) { retryFailedMessage(retryId); historyOffset = 0; }
      renderDirty=true; return;
    }
    sendDraft(); return;
  }
  if (keys.del) {
    if (!frenchTypist.cancel()) removeLastUtf8Character(draft);
    renderDirty = true; return;
  }
  if (frenchUi && keys.tab) { screenMode = ScreenMode::KeyHelp; keyHelpPage = 0; renderDirty = true; return; }
  if (frenchUi) { typeFrenchKeys(keys, draft, kMessageLimit); renderDirty = true; return; }
  if (keys.space) appendKeyboardText(draft, " ", kMessageLimit, false);
  for (const auto character : keys.word)
    if (character >= 0x20 && character <= 0x7e) { const char text[] = {character, '\0'}; appendKeyboardText(draft, text, kMessageLimit, false); }
  renderDirty = true;
}
}  // namespace

void setup() {
  Serial.begin(115200);
  sharedListsMutex = xSemaphoreCreateMutex();
  os::bindTask(os::Owner::Ui);
  auto config = M5.config(); config.output_power = true;
  M5Cardputer.begin(config, true); M5Cardputer.Display.setRotation(1); M5Cardputer.Display.setTextWrap(false);
  loadConfiguration();
  loadPlaces();
  M5Cardputer.Display.setBrightness(userBrightness());
#ifdef SUPACHAT_HOME_SSID
  // A network this device has never saved; every later boot finds it in NVS.
  if (std::none_of(wifiProfiles.begin(), wifiProfiles.end(), [](const WifiProfile &profile) { return profile.ssid == SUPACHAT_HOME_SSID; }))
    rememberWifi(SUPACHAT_HOME_SSID, SUPACHAT_HOME_PSK);
#endif
  startClock();
  applyVolumes();
  sampleBattery(true);
  drawBootSplash();
  uiCanvas.setPsram(false);
  // 256 colours (RGB332): the screen buffer at 32 KB instead of 64 KB. At 16 bits it left about 79 KB free with
  // Wi-Fi up, under what a secure connection needs, and no Cardputer reached the server (2026-11-22).
  uiCanvas.setColorDepth(8);
  uiCanvasReady = uiCanvas.createSprite(240, 135) != nullptr; uiCanvas.setTextWrap(false);
  stateMutex = xSemaphoreCreateMutex(); bootNonce = esp_random();
  os::begin();
  // Cardputer ADV's explicit SD bus keeps GPIO11 free for the TCA8418
  // keyboard interrupt. Default ESP32-S3 SPI pins would disable all keys.
  SPI.begin(kSdSckPin, kSdMisoPin, kSdMosiPin, kSdCsPin);
  loadOutboxLocked();
  sdReady = SD.begin(kSdCsPin, SPI, 25000000); loadHistory();
  Serial.println("setup: card done");
  keyboardReady = M5Cardputer.In_I2C.scanID(0x34, 400000);
  Serial.println("setup: keyboard done");
#ifndef SUPACHAT_NO_RADIO
  WiFi.mode(WIFI_STA); WiFi.setAutoReconnect(false); WiFi.persistent(false); WiFi.disconnect(false, false);
#endif
  Serial.println("setup: wifi done");
  if (kEspNowEnabled) initializeEspNow();
  Serial.println("setup: esp-now done");
  xTaskCreatePinnedToCore(networkTask, "supachat-net", 16384, nullptr, 1, nullptr, 0);
  xTaskCreatePinnedToCore(walkieTask, "supachat-ws", 12288, nullptr, 1, nullptr, 1);
  // Everything is up; the splash now waits for chat's first sync.
  Serial.printf("SUPACHAT ready node=%s wifi_profiles=%u sd=%d keyboard=%d board=%d\n", kDeviceId,
                wifiProfiles.size(), sdReady, keyboardReady, static_cast<int>(M5.getBoard()));
  showBootSplash();
  Serial.printf("BOOT %s at %u ms\n", os::bootText(os::boot()), millis());
  inputQuarantined = true;
  render();
}

static void loopBody();

void loop() {
  // The screen and keyboard live on the reserved floor, so this is a last resort. An out of
  // memory here drops to HOME, where the least is held.
  try {
    loopBody();
  } catch (const std::bad_alloc &) {
    if (stateMutex) xSemaphoreGive(stateMutex);
    os::recordFault(os::Owner::Ui, "out of memory, back to HOME");
    std::vector<library::Item>().swap(libraryItems);
    screenMode = ScreenMode::Home; renderDirty = true;
  }
}

static void loopBody() {
  if (serviceSleep()) return;
  M5Cardputer.update();
  if (M5Cardputer.BtnA.isPressed()) lastUserInputAt = millis();
  if (morningReload) { morningReload = false; loadMorningBrief(); renderDirty = true; }
  if (schoolDaysReload) { schoolDaysReload = false; loadSchoolDays(); renderDirty = true; }
  serviceClockTrust(); serviceNightCheckAwake(); judgePlaceScan(); servicePlaceSave(); serviceBrightnessLog(); serviceTasteLog(); sampleBattery(); handleKeyboard(); serviceRemote(); serviceFoxFinding(); serviceClockApps();
  if (ringingNow() != Ringing::None && M5Cardputer.BtnA.wasClicked()) {
    if (clockapps::reached(millis(), ringKeysFrom)) dismissRinging(true);
    delay(2); return;
  }
  if (chargingModeActive) {
    serviceChargingMode();
    if (!inputQuarantined && M5Cardputer.BtnA.wasClicked()) {
      if (chargingDimmed) {
        chargingDimmed = false;
        lastUserInputAt = millis();
        M5Cardputer.Display.setBrightness(kChargeBrightness);
        renderDirty = true;
      } else exitChargingMode();
    }
    if (!chargingDimmed && renderDirty && millis() - lastRenderAt >= 1000) render();
    delay(20); return;
  }
  serviceClockRender(); captureVoice(); serviceAudioPlayback(); serviceMessageNotification(); serviceMedia(); serviceIdleClock();
  if (idleClockShown && M5Cardputer.BtnA.wasClicked()) { setIdleClock(false); delay(2); return; }
  if (screenMode == ScreenMode::VoiceMessages || screenMode == ScreenMode::Walkie) {
    const bool spacePressed = M5Cardputer.Keyboard.isPressed() && M5Cardputer.Keyboard.keysState().space;
    if (spacePressed) {
      spaceReleaseStartedAt = 0;
      if (!spacePttHeld) { spacePttHeld = true; startVoiceRecording(); }
    } else if (spacePttHeld) {
      const uint32_t now = millis();
      if (spaceReleaseStartedAt == 0) spaceReleaseStartedAt = now;
      else if (now - spaceReleaseStartedAt >= kPttReleaseDebounceMs) {
        spacePttHeld = false; spaceReleaseStartedAt = 0; stopVoiceRecording();
      }
    }
    if (M5Cardputer.BtnA.wasClicked()) { screenMode = ScreenMode::Menu; renderDirty = true; }
  } else if (!inputQuarantined && M5Cardputer.BtnA.wasClicked()) {
    playNextTone();
    if (!goBackFromApp()) screenMode = screenMode == ScreenMode::Menu ? ScreenMode::Home : ScreenMode::Menu;
    renderDirty = true;
  }
  if (screenMode != ScreenMode::VoiceMessages && screenMode != ScreenMode::Walkie && spacePttHeld) { spacePttHeld = false; spaceReleaseStartedAt = 0; stopVoiceRecording(); }
  if (kEspNowEnabled && millis() - lastEspNowBeaconAt >= kEspNowBeaconMs) sendEspNowBeacon();
  if (homeBumpAt) { if (millis() - homeBumpAt >= kHomeBumpMs) homeBumpAt = 0; renderDirty = true; }
  if (screenMode == ScreenMode::Status && millis() - lastRenderAt >= 1000) renderDirty = true;
  if (screenMode == ScreenMode::Chat && chatNoticeAt && millis() - chatNoticeAt > 6000) { chatNoticeAt = 0; renderDirty = true; }
  serviceNearbySends();
  if (screenMode == ScreenMode::System && millis() - lastRenderAt >= 1000) renderDirty = true;
  if (readingMode && millis() - readingSince >= kReadingMs) { setReadingMode(false); renderDirty = true; }
  if (checkableList() && librarySelection < static_cast<int>(libraryItems.size()) && millis() - lastRenderAt >= 250 &&
      utf8CharacterCount(libraryItems[librarySelection].title) > (readingMode ? 17 : kCheckRowChars)) renderDirty = true;
  if (renderDirty && millis() - lastRenderAt >= kRenderIntervalMs) render();
  delay(2);
}
