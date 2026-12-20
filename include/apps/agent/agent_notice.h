#pragma once
#include <stdint.h>
#include <cstring>
namespace apps { namespace agent { namespace notice {
enum class Kind : uint8_t { Offline, Reconnecting, Ready, Lost, Service, Timeout, Mic, Empty, Busy, Overflow, Auth, OwnedElsewhere, NoInternet };
constexpr uint32_t kReconnectMs=4000;
inline bool needsWifi(Kind k){return k==Kind::Offline||k==Kind::Reconnecting||k==Kind::Lost;}
inline bool connectionNotice(Kind k){return needsWifi(k)||k==Kind::Ready;}
// Joined Wi-Fi that reaches nothing: B still opens Wi-Fi, but Wi-Fi being
// "connected" doesn't clear it (so it is not a connection notice).
inline bool offersWifi(Kind k){return needsWifi(k)||k==Kind::NoInternet;}
// Real errors read as errors: worried eyes, a short red title, one line of
// help. Connection progress (Reconnecting, Ready) is not an error: no title,
// neutral eyes.
inline bool isError(Kind k){return k!=Kind::Reconnecting&&k!=Kind::Ready;}
inline const char* title(Kind k){
 switch(k){
 case Kind::Offline:return "No Wi-Fi";
 case Kind::Lost:return "Wi-Fi dropped";
 case Kind::NoInternet:return "No internet";
 case Kind::Service:return "Can't connect";
 case Kind::Timeout:return "Timed out";
 case Kind::Mic:return "Mic problem";
 case Kind::Empty:return "Didn't hear you";
 case Kind::Busy:return "Busy";
 case Kind::Overflow:return "Too long";
 case Kind::Auth:return "Sign-in needed";
 case Kind::OwnedElsewhere:return "Different account";
 default:return nullptr;
 }
}
inline const char* message(Kind k){
 switch(k){
 case Kind::Offline:return "I need Wi-Fi to chat.";
 case Kind::Reconnecting:return "Reconnecting to Wi-Fi...";
 case Kind::Ready:return "I'm connected. Hold A+B to talk.";
 case Kind::Lost:return "Say that again once I'm back.";
 case Kind::NoInternet:return "This Wi-Fi isn't online.";
 case Kind::Timeout:return "That took too long. Try again.";
 case Kind::Mic:return "I couldn't start the mic.";
 case Kind::Empty:return "Tap C and speak.";
 case Kind::Busy:return "I need a moment. Try again.";
 case Kind::Overflow:return "I couldn't send all of that.";
 case Kind::Auth:return "Check my setup in Settings.";
 case Kind::OwnedElsewhere:return "This Kami is on another account.";
 default:return "My server isn't answering.";
 }
}
// The eyes for a notice: an emotion preset name (Home renderer and eye rig).
inline const char* emotion(Kind k){return isError(k)?"worried":"neutral";}
inline Kind classify(const char* error,bool wifi){
 const char* e=error?error:"";
 if(!strcmp(e,"Reconnecting Wi-Fi"))return Kind::Reconnecting;
 if(!strcmp(e,"WiFi not connected"))return Kind::Offline;
 if(!strcmp(e,"No internet"))return Kind::NoInternet;
 if(strstr(e,"Mic"))return Kind::Mic;
 if(strstr(e,"No audio"))return Kind::Empty;
 if(strstr(e,"memory")||strstr(e,"PSRAM")||strstr(e,"System busy"))return Kind::Busy;
 // Registration answered 409 device_owned_by_another_account (agent_transport).
 if(strstr(e,"belongs to another account"))return Kind::OwnedElsewhere;
 // Flow 7 offline: the take was saved as a pending turn (not an error).
 if(strstr(e,"401")||strstr(e,"403")||strstr(e,"Unauthorized")||strstr(e,"unauthorized"))return Kind::Auth;
 if(!wifi)return Kind::Lost;
 if(strstr(e,"overflow"))return Kind::Overflow;
 if(strstr(e,"timed out")||strstr(e,"timeout"))return Kind::Timeout;
 return Kind::Service;
}
// The footer under every notice: the buttons that act on it.
inline const char* hint(Kind k){
 if(offersWifi(k))return "A Back   B Wi-Fi";
 if(k==Kind::Auth)return "A Back   B Settings";
 // Retrying can't change the owner.
 return k==Kind::OwnedElsewhere?"A Back":"A Back   A+B Retry";
}
inline Kind connectionTick(Kind k,bool wifi,uint32_t age){
 if(!connectionNotice(k))return k;
 if(wifi)return Kind::Ready;
 if(k==Kind::Ready)return Kind::Offline;
 if(k==Kind::Reconnecting&&age>=kReconnectMs)return Kind::Offline;
 return k;
}
// Ignore releases from the gesture that produced the notice. Actions require
// a new tap/chord after both buttons have been released at least once.
struct InputGate {
 bool armed=false;
 void reset(){armed=false;}
 void sample(bool a,bool b){if(!a&&!b)armed=true;}
};
}}}
