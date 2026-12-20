"""In-memory SD card for host tests of the real receipt and outbox code.

HAL_SD_H replaces hal/hal_sd.h. FAKE_CARD defines the card (`files`), fault
switches, an outbox IoBackend on the same files, and builders for receipts that
older firmware left in /kami/outbox.log."""

HAL_SD_H = r'''
#pragma once
#include <cstddef>
#include <cstdint>
namespace hal { namespace sd {
enum class PathState : uint8_t { Present, Absent, Error };
struct DirectoryReader { void* handle = nullptr; };
enum class DirectoryResult { Entry, End, Error };
PathState pathState(const char*, size_t* bytes = nullptr);
bool exists(const char*);
bool fileInfo(const char*, size_t&, uint32_t&);
size_t readFile(const char*, char*, size_t);
bool writeFile(const char*, const uint8_t*, size_t);
bool replaceFile(const char*, const char*);
bool removeFile(const char*);
bool ensureDir(const char*);
bool openDirectory(const char*, DirectoryReader&);
DirectoryResult nextDirectoryEntry(DirectoryReader&, char*, size_t, bool&);
void closeDirectory(DirectoryReader&);
} }
'''

FAKE_CARD = r'''
#include "hal/hal_sd.h"
#include "services/outbox.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>
std::map<std::string,std::string> files;
std::set<std::string> folders;
bool sdMounted=true,failWrite=false,failSwap=false;
std::string unreadable;        // any path containing this text answers with a card error
int writesUntilPowerCut=-1;    // card changes left before the power goes; -1 = never
bool powerCut(){if(writesUntilPowerCut<0)return false;if(writesUntilPowerCut==0)return true;--writesUntilPowerCut;return false;}
bool faulty(const std::string& p){return !sdMounted||(!unreadable.empty()&&p.find(unreadable)!=std::string::npos);}
std::string parent(const std::string& p){return p.substr(0,p.rfind('/'));}
void put(const std::string& p,const std::string& body){files[p]=body;for(auto d=parent(p);!d.empty();d=parent(d))folders.insert(d);}
namespace hal { namespace sd {
PathState pathState(const char* p,size_t* n){if(faulty(p))return PathState::Error;auto it=files.find(p);if(it==files.end()){return folders.count(p)?PathState::Error:PathState::Absent;}if(n)*n=it->second.size();return PathState::Present;}
bool exists(const char* p){return !faulty(p)&&(files.count(p)||folders.count(p));}
size_t readFile(const char* p,char* out,size_t cap){if(faulty(p)||!files.count(p)||!cap)return 0;const auto& s=files[p];const size_t n=s.size()<cap-1?s.size():cap-1;memcpy(out,s.data(),n);out[n]=0;return n;}
bool writeFile(const char* p,const uint8_t* d,size_t n){
  if(faulty(p)||failWrite||!folders.count(parent(p)))return false;
  if(powerCut()){files[p]=std::string((const char*)d,n/2);return false;}  // torn
  files[p]=std::string((const char*)d,n);return true;}
bool replaceFile(const char* from,const char* to){
  if(faulty(from)||faulty(to)||failWrite||!files.count(from))return false;
  if(powerCut())return false;
  const std::string body=files[from];files.erase(to);
  if(powerCut())return false;  // old file gone, new one not renamed yet
  files.erase(from);files[to]=body;return true;}
bool removeFile(const char* p){if(faulty(p)||failWrite||powerCut())return false;return files.erase(p)>0;}
bool ensureDir(const char* p){if(faulty(p)||failWrite||!(std::string(p).rfind('/')==0||folders.count(parent(p))))return false;folders.insert(p);return true;}
struct Listing{std::vector<std::string> names;size_t at=0;};
bool openDirectory(const char* p,DirectoryReader& r){
  if(faulty(p)||!folders.count(p)||r.handle)return false;
  auto* l=new Listing;const std::string prefix=std::string(p)+"/";
  for(const auto& f:files)if(!f.first.compare(0,prefix.size(),prefix)&&f.first.find('/',prefix.size())==std::string::npos)l->names.push_back(f.first.substr(prefix.size()));
  r.handle=l;return true;}
DirectoryResult nextDirectoryEntry(DirectoryReader& r,char* out,size_t cap,bool& dir){
  if(!sdMounted||!r.handle)return DirectoryResult::Error;auto* l=(Listing*)r.handle;
  if(l->at>=l->names.size())return DirectoryResult::End;
  snprintf(out,cap,"%s",l->names[l->at++].c_str());dir=false;return DirectoryResult::Entry;}
void closeDirectory(DirectoryReader& r){delete (Listing*)r.handle;r.handle=nullptr;}
} }
static bool ioMounted(){return sdMounted;}
static bool ioEnsureDir(const char* p){return hal::sd::ensureDir(p);}
static bool ioExists(const char* p){return sdMounted&&files.count(p)>0u;}
static size_t ioReadAll(const char* p,char* d,size_t cap){return hal::sd::readFile(p,d,cap);}
static bool ioAppend(const char* p,const uint8_t* d,size_t n){if(!sdMounted||failWrite||powerCut())return false;files[p].append((const char*)d,n);return true;}
static bool ioSwap(const char*,const char*,const char* dst,const uint8_t* d,size_t n){if(!sdMounted||failWrite||failSwap||powerCut())return false;put(dst,std::string((const char*)d,n));return true;}
static bool ioPromote(const char*,const char*){return sdMounted;}
static bool ioRunAsync(void(*fn)(void*),void* c){if(fn)fn(c);return true;}
static bool ioRunSync(bool(*fn)(void*),void* c,uint32_t){return fn?fn(c):false;}
static uint32_t ioNowMs(){return 1000u;}
static bool ioRemove(const char* p){files.erase(p);return true;}
static bool ioListDir(const char*,void(*)(const char*,bool,void*),void*){return sdMounted;}
static const services::outbox::IoBackend kIo={ioMounted,ioEnsureDir,ioExists,ioReadAll,ioAppend,ioSwap,ioPromote,
  ioRunAsync,ioRunSync,ioNowMs,nullptr,ioRemove,ioListDir,nullptr,ioAppend};
// One log line exactly as firmware up to v0.1.239 wrote it.
std::string logLine(const std::string& body){
  uint32_t crc=~0u;for(unsigned char c:body){crc^=c;for(int b=0;b<8;++b)crc=(crc>>1)^((crc&1)?0xEDB88320u:0);}
  char tail[16];snprintf(tail,sizeof(tail),"\t%08lx\n",(unsigned long)~crc);return body+tail;}
std::string logReceipt(const std::string& path,const std::string& owner,const std::string& sent="",
                       uint32_t bytes=0,uint32_t modified=0){
  std::string out=logLine("RC\t"+path+"\t1\t"+(owner.empty()?"-":owner)+"\t0\t0\t0\t0\t-");
  if(!sent.empty())out+=logLine("RS\t"+path+"\t"+sent+"\t"+std::to_string(bytes)+"\t"+std::to_string(modified));
  return out;}
std::string logStart(){return logLine("V\t2")+logLine("M\t1");}
'''
