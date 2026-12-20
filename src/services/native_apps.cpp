#include "services/native_apps.h"
#ifdef ORIGAMI_NATIVE_APPS
#include "config/native_apps.h"
#include <ArduinoJson.h>
#include <esp_elf.h>
#include <esp_heap_caps.h>
#include <mbedtls/pk.h>
#include <mbedtls/sha256.h>
#include <stdio.h>
#include <atomic>
#include <string.h>
namespace services { namespace native_apps {
namespace {
#include "native_app_symbols.inc"
struct PsramAllocator : ArduinoJson::Allocator {
    void* allocate(size_t n) override{return heap_caps_malloc(n,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);}
    void deallocate(void* p) override{heap_caps_free(p);}
    void* reallocate(void* p,size_t n) override{return heap_caps_realloc(p,n,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);}
};
esp_elf_t module{};
enum class State { Idle, Preparing, Ready, Active, Retired };
std::atomic<State> state{State::Idle};
std::atomic<bool> registered{false};
void destroy(){esp_elf_deinit(&module);memset(&module,0,sizeof(module));state.store(State::Idle,std::memory_order_release);}
int nibble(char c){return c>='0'&&c<='9'?c-'0':c>='a'&&c<='f'?c-'a'+10:-1;}
}
bool verify(const char* id,const char* name,const char* version,unsigned abi,
            const char* digest,const char* signature,const char* icon){
    if(abi!=KAMI_NATIVE_ABI_VERSION || !id||!name||!version||!digest||!signature || strlen(digest)!=64 || strlen(signature)!=512)return false;
    if(icon){if(strlen(icon)!=100)return false;for(unsigned i=0;i<100;++i)if(nibble(icon[i])<0)return false;}
    struct VerifyScratch { char message[384]; uint8_t sig[256]; uint8_t hash[32]; };
    auto* scratch=static_cast<VerifyScratch*>(heap_caps_malloc(sizeof(VerifyScratch),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
    if(!scratch)return false;
    const int n=icon
        ?snprintf(scratch->message,sizeof(scratch->message),"KAMI-NATIVE-2\n%s\n%s\n%s\n%u\n%s\n%s\n",id,name,version,abi,digest,icon)
        :snprintf(scratch->message,sizeof(scratch->message),"KAMI-NATIVE-1\n%s\n%s\n%s\n%u\n%s\n",id,name,version,abi,digest);
    if(n<0||size_t(n)>=sizeof(scratch->message)){heap_caps_free(scratch);return false;}
    for(size_t i=0;i<sizeof(scratch->sig);++i){int a=nibble(signature[2*i]),b=nibble(signature[2*i+1]);if(a<0||b<0){heap_caps_free(scratch);return false;}scratch->sig[i]=(a<<4)|b;}
    if(mbedtls_sha256(reinterpret_cast<const uint8_t*>(scratch->message),n,scratch->hash,0)){heap_caps_free(scratch);return false;}
    mbedtls_pk_context key;mbedtls_pk_init(&key);
    const bool ok=mbedtls_pk_parse_public_key(&key,reinterpret_cast<const uint8_t*>(config::native_apps::publicKey),sizeof(config::native_apps::publicKey))==0 &&
        mbedtls_pk_verify(&key,MBEDTLS_MD_SHA256,scratch->hash,sizeof(scratch->hash),scratch->sig,sizeof(scratch->sig))==0;
    mbedtls_pk_free(&key);heap_caps_free(scratch);return ok;
}
void discardPrepared(){State expected=State::Ready;if(state.compare_exchange_strong(expected,State::Preparing))destroy();}
void retire(){State expected=State::Active;state.compare_exchange_strong(expected,State::Retired);}
void collect(){State expected=State::Retired;if(state.compare_exchange_strong(expected,State::Preparing))destroy();}
bool prepare(const uint8_t* bytes,size_t size){
    if(!bytes||!size||size>kMaxBytes)return false;
    State idle=State::Idle;if(!state.compare_exchange_strong(idle,State::Preparing))return false;
    if(!registered.load(std::memory_order_acquire)){if(esp_elf_register_symbol(kSymbols)){state.store(State::Idle,std::memory_order_release);return false;}registered.store(true,std::memory_order_release);}
    // KAPP need not align the ELF. Relocation borrows immutable aligned bytes directly when 4-byte aligned.
    uint8_t* aligned=nullptr;
    const uint8_t* elfSrc=bytes;
    if((reinterpret_cast<uintptr_t>(bytes)&3u)!=0u){
        aligned=static_cast<uint8_t*>(heap_caps_malloc(size,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
        if(!aligned){state.store(State::Idle,std::memory_order_release);return false;}
        memcpy(aligned,bytes,size);
        elfSrc=aligned;
    }
    esp_elf_init(&module);
    int status=esp_elf_relocate(&module,elfSrc,size);
    if(aligned)heap_caps_free(aligned);
    if(status){destroy();return false;}
    state.store(State::Ready,std::memory_order_release);return true;
}
bool prepareKapp(const uint8_t* kappBytes,size_t kappSize,const char* expectedId,bool requireSignature){
    if(!kappBytes||kappSize<12||memcmp(kappBytes,"KAPP",4)!=0)return false;
    auto le32=[](const uint8_t* p){return uint32_t(p[0])|(uint32_t(p[1])<<8)|(uint32_t(p[2])<<16)|(uint32_t(p[3])<<24);};
    if(le32(kappBytes+4)!=1)return false;
    const size_t manifestLen=le32(kappBytes+8);
    if(!manifestLen||manifestLen>1024||manifestLen>kappSize-12)return false;
    PsramAllocator allocator;
    JsonDocument doc(&allocator);
    if(deserializeJson(doc,kappBytes+12,manifestLen,DeserializationOption::NestingLimit(4))||!doc.is<JsonObject>())return false;
    const char* id=doc["id"]|"";
    const char* name=doc["name"]|"";
    const char* version=doc["version"]|"";
    const char* kind=doc["kind"]|"";
    const char* entry=doc["entry"]|"";
    const char* shaHex=doc["source_sha256"]|"";
    const unsigned abi=doc["native_abi"]|0;
    const size_t srcBytes=doc["source_bytes"]|0;
    const size_t dataBytes=doc["data_bytes"]|0;
    if(strcmp(kind,"native")!=0||strcmp(entry,"app.elf")!=0||(doc["api"]|0)!=1)return false;
    if(abi!=KAMI_NATIVE_ABI_VERSION||!srcBytes||srcBytes>kMaxBytes||dataBytes!=0)return false;
    if(expectedId&&expectedId[0]&&strcmp(id,expectedId)!=0)return false;
    if(kappSize-12-manifestLen!=srcBytes||strlen(shaHex)!=64)return false;
    const uint8_t* elf=kappBytes+12+manifestLen;
    uint8_t digest[32];
    if(mbedtls_sha256(elf,srcBytes,digest,0)!=0)return false;
    static const char kHex[]="0123456789abcdef";
    char actual[65];
    for(unsigned i=0;i<32;++i){actual[i*2]=kHex[digest[i]>>4];actual[i*2+1]=kHex[digest[i]&15];}
    actual[64]='\0';
    if(strcmp(actual,shaHex)!=0)return false;
    if(requireSignature){
        const char* sig=doc["signature"]|"";
        const char* icon=doc["icon"].isNull()?nullptr:doc["icon"].as<const char*>();
        if(!verify(id,name,version,abi,shaHex,sig,icon))return false;
    }
    return prepare(elf,srcBytes);
}
bool activate(void*& descriptor){
    descriptor=nullptr;State ready=State::Ready;
    if(!state.compare_exchange_strong(ready,State::Active))return false;
    const int status=esp_elf_request(&module,0,0,reinterpret_cast<char**>(&descriptor));
    if(status||!descriptor){descriptor=nullptr;retire();return false;}return true;
}
} }
#endif
