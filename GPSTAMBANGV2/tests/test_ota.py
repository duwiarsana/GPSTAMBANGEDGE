"""OTA image/HTTP state and browser-result tests. Flash/network APIs are mocked;
SHA-256 uses real OpenSSL, and compiled ESP32 binaries are checked when present.
"""
from pathlib import Path
import hashlib,json,struct,subprocess,tempfile,shlex
ROOT=Path(__file__).resolve().parents[1]
MAGIC=b'GPSTAMBANGV2OTA!'

def identity(role):
    prefix=MAGIC+bytes([1,role,0,0]);h=2166136261
    for b in prefix:h=((h^b)*16777619)&0xffffffff
    return prefix+struct.pack('<I',h)

def image(role=1,marker=True,double=False):
    payload=bytearray(1024);struct.pack_into('<I',payload,0,0xabcd5432)
    if marker:payload[301:325]=identity(role)
    if double:payload[700:724]=identity(role)
    header=bytearray(24);header[0]=0xe9;header[1]=1;header[23]=1
    data=header+struct.pack('<II',0x3f400020,len(payload))+payload
    checksum=0xef
    for b in payload:checksum^=b
    while (len(data)+1)%16:data.append(0)
    data.append(checksum)
    return bytes(data)+hashlib.sha256(data).digest()

HTTP=r'''
#pragma once
#include <cstdint>
#include <cstddef>
#include <string>
#include <vector>
#include <map>
#include <functional>
#include <cstring>
using esp_err_t=int;using httpd_handle_t=void*;
constexpr int ESP_OK=0,ESP_FAIL=-1,HTTP_POST=1,HTTP_OPTIONS=2,HTTPD_SOCK_ERR_TIMEOUT=-3;
struct httpd_req_t {size_t content_len=0;std::vector<uint8_t> bytes;size_t pos=0,chunk=1024;int delay=0;bool stall=false,disconnected=false,replyFails=false;std::string status="200 OK",response;std::map<std::string,std::string> headers;};
struct httpd_config_t {int server_port=80,ctrl_port=0,stack_size=0,max_open_sockets=0,recv_wait_timeout=0,send_wait_timeout=0;};
#define HTTPD_DEFAULT_CONFIG() httpd_config_t{}
struct httpd_uri_t {const char*uri=nullptr;int method=0;esp_err_t(*handler)(httpd_req_t*)=nullptr;};
extern uint32_t ticks;extern std::function<void()> onRead;extern bool startFails,registerFails;extern int stops;extern httpd_config_t lastConfig;
inline uint32_t millis(){return ticks;}
inline void vTaskDelay(int n){ticks+=n;}
inline int esp_task_wdt_status(void*){return -1;}
inline void esp_task_wdt_reset(){}
inline int httpd_req_recv(httpd_req_t*r,char*b,size_t n){if(onRead)onRead();ticks+=r->delay;if(r->stall){ticks+=2000;return HTTPD_SOCK_ERR_TIMEOUT;}if(r->disconnected||r->pos==r->bytes.size())return 0;n=std::min(n,std::min(r->chunk,r->bytes.size()-r->pos));memcpy(b,r->bytes.data()+r->pos,n);r->pos+=n;return n;}
inline int httpd_resp_set_hdr(httpd_req_t*r,const char*k,const char*v){r->headers[k]=v;return 0;}
inline int httpd_resp_set_status(httpd_req_t*r,const char*s){r->status=s;return 0;}
inline int httpd_resp_set_type(httpd_req_t*,const char*){return 0;}
inline int httpd_resp_sendstr(httpd_req_t*r,const char*s){r->response=s;return r->replyFails?-1:0;}
inline int httpd_resp_send(httpd_req_t*r,const char*s,int n){r->response=s?std::string(s,n):"";return 0;}
inline int httpd_start(httpd_handle_t*h,const httpd_config_t*c){lastConfig=*c;*h=startFails?nullptr:(void*)1;return startFails?-1:0;}
inline int httpd_stop(httpd_handle_t){++stops;return 0;}
inline int httpd_register_uri_handler(httpd_handle_t,httpd_uri_t*){return registerFails?-1:0;}
'''
PARTITIONS=r'''
#pragma once
#include <cstdint>
struct esp_partition_t{uint32_t address,size;};
extern esp_partition_t runningPartition,nextPartition;extern bool partitionMissing;
inline const esp_partition_t* esp_ota_get_running_partition(){return &runningPartition;}
inline const esp_partition_t* esp_ota_get_next_update_partition(void*){return partitionMissing?nullptr:&nextPartition;}
'''
SHA=r'''
#pragma once
#include <openssl/evp.h>
extern bool shaStartFails,shaUpdateFails,shaFinishFails;
struct mbedtls_sha256_context{EVP_MD_CTX*ctx=nullptr;};
inline void mbedtls_sha256_init(mbedtls_sha256_context*c){c->ctx=nullptr;}
inline int mbedtls_sha256_starts(mbedtls_sha256_context*c,int){if(shaStartFails)return -1;c->ctx=EVP_MD_CTX_new();return c->ctx&&EVP_DigestInit_ex(c->ctx,EVP_sha256(),nullptr)==1?0:-1;}
inline int mbedtls_sha256_update(mbedtls_sha256_context*c,const uint8_t*p,size_t n){return !shaUpdateFails&&EVP_DigestUpdate(c->ctx,p,n)==1?0:-1;}
inline int mbedtls_sha256_finish(mbedtls_sha256_context*c,uint8_t*out){unsigned int n=0;return !shaFinishFails&&EVP_DigestFinal_ex(c->ctx,out,&n)==1&&n==32?0:-1;}
inline void mbedtls_sha256_free(mbedtls_sha256_context*c){EVP_MD_CTX_free(c->ctx);c->ctx=nullptr;}
'''
CORE=r'''
#include <cassert>
#include <fstream>
#include <iostream>
#include <iterator>
#include "esp_http_server.h"
#include "esp_ota_ops.h"
uint32_t ticks=0;std::function<void()>onRead;bool startFails=false,registerFails=false;int stops=0;httpd_config_t lastConfig;
esp_partition_t runningPartition{0x10000,1310720},nextPartition{0x150000,1310720};bool partitionMissing=false;
bool shaStartFails=false,shaUpdateFails=false,shaFinishFails=false;
constexpr int U_FLASH=0;
struct Updater {
 bool running=false,activated=false,beginFails=false,writeFails=false,endFails=false;
 size_t expected=0;int begins=0,ends=0,aborts=0;std::vector<uint8_t> bytes;
 bool isRunning(){return running;}
 void abort(){running=false;++aborts;}
 bool begin(size_t n,int command){assert(command==U_FLASH);++begins;expected=n;running=!beginFails;return running;}
 size_t write(uint8_t*p,size_t n){if(writeFails)return n?n-1:0;bytes.insert(bytes.end(),p,p+n);return n;}
 bool end(bool partial){assert(!partial);++ends;if(endFails)return false;assert(bytes.size()==expected);running=false;activated=true;return true;}
}Update;
#define GPS_OTA_DEVICE_ROLE 1
#include "ota_portal.h"
std::vector<uint8_t>readFile(const char*p){std::ifstream f(p,std::ios::binary);return std::vector<uint8_t>(std::istreambuf_iterator<char>(f),{});}
void reset(){ticks=0;Update={};onRead={};startFails=registerFails=partitionMissing=shaStartFails=shaUpdateFails=shaFinishFails=false;runningPartition={0x10000,1310720};nextPartition={0x150000,1310720};otaHttpServer=nullptr;otaPhase.store(OTA_IDLE);otaPortalOpen.store(true);otaLastActivity.store(0);otaRebootStarted.store(0);}
httpd_req_t request(const std::vector<uint8_t>&b){httpd_req_t r;r.bytes=b;r.content_len=b.size();return r;}
void rejected(httpd_req_t&r){otaReceive(&r);assert(r.response.find("\"ok\":false")!=std::string::npos);assert(!Update.activated&&otaPhase.load()==OTA_IDLE);assert(!Update.ends);}
int main(int argc,char**argv){if(argc==3){reset();auto r=request(readFile(argv[2]));if(std::string(argv[1])=="--accept"){otaReceive(&r);assert(Update.activated&&Update.ends==1&&r.status=="200 OK");}else rejected(r);return 0;}assert(argc>=7);auto good=readFile(argv[1]),wrong=readFile(argv[2]),missing=readFile(argv[3]),twice=readFile(argv[4]),badHash=readFile(argv[5]),trailing=readFile(argv[6]);
 for(size_t chunk:{size_t(1),size_t(7),size_t(1024)}){reset();auto r=request(good);r.chunk=chunk;otaReceive(&r);assert(Update.activated&&Update.ends==1&&otaPhase.load()==OTA_REBOOT&&r.status=="200 OK");assert(r.response.find("\"ok\":true")!=std::string::npos);assert(!otaPortalShouldExit());ticks+=2000;assert(otaPortalShouldExit());}
 for(auto b:{wrong,missing,twice,badHash,trailing}){reset();auto r=request(b);rejected(r);assert(Update.aborts==1);}
 reset();auto r=request(good);r.bytes.resize(good.size()/2);rejected(r);assert(Update.aborts==1);
 reset();r=request(good);r.content_len=0;rejected(r);assert(!Update.begins);
 reset();r=request(good);r.content_len=nextPartition.size+1;rejected(r);assert(r.status=="413 Payload Too Large"&&!Update.begins);
 reset();partitionMissing=true;r=request(good);rejected(r);assert(!Update.begins);
 reset();nextPartition.address=runningPartition.address;r=request(good);rejected(r);assert(!Update.begins);
 reset();Update.beginFails=true;r=request(good);rejected(r);assert(r.status=="500 Internal Server Error");
 reset();Update.writeFails=true;r=request(good);rejected(r);assert(Update.aborts==1);
 reset();Update.endFails=true;r=request(good);otaReceive(&r);assert(Update.ends==1&&Update.aborts==1&&!Update.activated&&otaPhase.load()==OTA_IDLE&&r.status=="500 Internal Server Error");
 reset();r=request(good);r.stall=true;rejected(r);assert(ticks>=15000&&ticks<18000&&r.status=="408 Request Timeout");
 reset();r=request(good);r.chunk=1;r.delay=1100;rejected(r);assert(ticks>=180000&&ticks<182000&&r.status=="408 Request Timeout");
 reset();ticks=179999;otaLastActivity.store(0);r=request(good);r.delay=10;onRead=[](){assert(otaPhase.load()==OTA_UPLOADING&&!otaPortalShouldExit());};otaReceive(&r);assert(Update.activated);
 reset();otaPhase.store(OTA_UPLOADING);ticks=1000000;assert(!otaPortalShouldExit()&&!otaReserveConfigSave());r=request(good);otaReceive(&r);assert(r.status=="409 Conflict"&&!Update.begins);
 reset();ticks=180000;assert(otaPortalShouldExit()&&otaPhase.load()==OTA_CLOSING);r=request(good);otaReceive(&r);assert(r.status=="409 Conflict"&&!Update.begins);
 reset();ticks=179999;otaPortalTouch();ticks=180001;assert(!otaPortalShouldExit());
 reset();ticks=UINT32_MAX-20;otaPortalTouch();ticks=100;assert(!otaPortalShouldExit());
 reset();assert(otaReserveConfigSave());r=request(good);otaReceive(&r);assert(r.status=="409 Conflict"&&!Update.begins);
 reset();r=request(good);r.replyFails=true;otaReceive(&r);assert(Update.activated&&otaPhase.load()==OTA_REBOOT); // lost response is an uncertain result for the browser
 reset();shaStartFails=true;r=request(good);rejected(r);assert(Update.aborts==1);
 reset();shaUpdateFails=true;r=request(good);rejected(r);assert(Update.aborts==1);
 reset();shaFinishFails=true;r=request(good);rejected(r);assert(Update.aborts==1);
 reset();assert(otaStartService());assert(lastConfig.server_port==81&&lastConfig.recv_wait_timeout==2);otaStopService();assert(otaPhase.load()==OTA_CLOSING&&!otaPortalOpen.load());
 reset();startFails=true;assert(!otaStartService()&&!otaPortalOpen.load());
 reset();registerFails=true;assert(!otaStartService()&&!otaPortalOpen.load());
 reset();r={};otaOptions(&r);assert(r.headers["Access-Control-Allow-Origin"]=="*"&&r.headers["Access-Control-Allow-Headers"]=="Content-Type");
 // Candidate binaries are real target builds; every accepted image has one valid identity and SHA.
 for(int i=7;i<argc;++i){auto b=readFile(argv[i]);OtaImageGate g(i==7?1:2,b.size());for(size_t p=0;p<b.size();p+=1024)assert(g.feed(b.data()+p,std::min(size_t(1024),b.size()-p)));assert(g.finish());}
 std::cout<<"OTA: exact sizes, image roles/layout/checksum/SHA, interrupted uploads, flash failures, deadlines, portal races and response-loss states passed\n";
}
'''

JS=r'''
const fs=require('fs'),vm=require('vm'),assert=require('assert');
let script=fs.readFileSync(process.argv[2],'utf8').split('R"OTAJS(')[1].split(')OTAJS"')[0].replace('<script>','').replace('</script>','').replace('%OTA_AVAILABLE%','true').replace('%OTA_MAX%','1310720').replaceAll('%OTA_ROLE%','EXCA');
function setup(){let elements={};for(let id of ['otaForm','firmwareFile','btnUpload','otaStatus','bar','txt','prg'])elements[id]={style:{},disabled:false,files:[{name:'exca_binary.ino.bin',size:1024}]};let save={disabled:false},last;
 class XHR{constructor(){this.upload={};last=this;}open(method,url){this.url=url;}setRequestHeader(){}send(file){assert.equal(file.size,1024);}}
 let context={document:{getElementById:id=>elements[id],querySelector:()=>save},window:{location:{hostname:'192.168.4.1'}},XMLHttpRequest:XHR,JSON};vm.runInNewContext(script,context);elements.otaForm.onsubmit({preventDefault(){}});assert.equal(last.url,'http://192.168.4.1:81/update');return {e:elements,save,x:last};}
for(let [status,text,success] of [[200,'FAIL',false],[200,'{"ok":false,"state":"failed","message":"bad"}',false],[500,'{"ok":true,"state":"accepted"}',false],[200,'{"ok":true,"state":"accepted"}',true]]){let t=setup();t.x.status=status;t.x.responseText=text;t.x.onload();assert.equal(t.e.btnUpload.disabled,success);assert.equal(t.e.otaStatus.style.color,success?'#10b981':'#f87171');}
for(let event of ['onerror','ontimeout','onabort']){let t=setup();t.x[event]();assert(!t.e.btnUpload.disabled&&!t.save.disabled);assert(t.e.otaStatus.textContent.includes('belum dapat dipastikan'));}
let t=setup();t.x.upload.onprogress({lengthComputable:true,loaded:1024,total:1024});assert(t.e.txt.innerText.includes('Menunggu verifikasi'));assert(!t.e.otaStatus.textContent.includes('diterima'));
console.log('OTA browser: HTTP/body success contract, malformed responses, progress-vs-validation and network/timeout/abort feedback passed');
'''

def run():
    for name in ('ota_image_gate.h','ota_portal.h','ota_browser_script.h'):
        assert (ROOT/'exca_binary'/name).read_bytes()==(ROOT/'dt_binary'/name).read_bytes()
    flags=shlex.split(subprocess.check_output(['pkg-config','--cflags','--libs','openssl'],text=True))
    with tempfile.TemporaryDirectory(prefix='gps-ota-') as td:
        td=Path(td);(td/'mbedtls').mkdir()
        for name,data in [('esp_http_server.h',HTTP),('esp_ota_ops.h',PARTITIONS),('mbedtls/sha256.h',SHA),('test.cpp',CORE),('test.js',JS)]: (td/name).write_text(data)
        data=[image(),image(2),image(marker=False),image(double=True),image()[:-1]+bytes([image()[-1]^1]),image()+b'junk']
        files=[]
        for i,b in enumerate(data):p=td/f'image{i}.bin';p.write_bytes(b);files.append(str(p))
        actual=[]
        for unit in ('exca','dt'):
            p=Path(f'/private/tmp/gpstambangv2-{unit}-verified/{unit}_binary.ino.bin')
            if p.exists():
                b=p.read_bytes();assert hashlib.sha256(b[:-32]).digest()==b[-32:]
                # Old builds have no marker; run with --built after compiling this OTA revision.
                if identity(1 if unit=='exca' else 2) in b:actual.append(str(p))
        subprocess.run(['clang++','-std=c++17','-fsanitize=address,undefined','-I',str(td),'-I',str(ROOT/'exca_binary'),str(td/'test.cpp'),*flags,'-o',str(td/'test')],check=True)
        subprocess.run([str(td/'test'),*files,*actual],check=True,timeout=30)
        invalid=[]
        for index,value in [(0,0xff),(12,2),(-33,image()[-33]^1)]:
            b=bytearray(image());b[index]=value;b[-32:]=hashlib.sha256(b[:-32]).digest();invalid.append(bytes(b))
        invalid.append(image()[:-32])
        for i,b in enumerate(invalid):
            p=td/f'invalid{i}.bin';p.write_bytes(b)
            subprocess.run([str(td/'test'),'--reject',str(p)],check=True,timeout=15)
        if len(actual)==2:
            subprocess.run([str(td/'test'),'--accept',actual[0]],check=True,timeout=30)
            subprocess.run([str(td/'test'),'--reject',actual[1]],check=True,timeout=30)
        subprocess.run(['node',str(td/'test.js'),str(ROOT/'exca_binary/ota_browser_script.h')],check=True,timeout=15)
        if actual:print('Compiled ESP32 application images: layout, marker and SHA verified:',len(actual))
        else:print('No OTA-marked target builds yet; run again after compilation to check target binaries.')

if __name__=='__main__':run()
