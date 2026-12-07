"""Host fault-injection tests for real relay storage and TCP receive code.
Mocks emulate API failures/reset states, not physical FAT/power-loss behavior.
Run: python3 GPSTAMBANGV2/tests/test_relay_transfer.py
"""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
assert (ROOT/'dt_binary/p2p_transfer_checks.h').read_bytes() == (ROOT/'exca_binary/p2p_transfer_checks.h').read_bytes()
ARDUINO = r'''
#pragma once
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <algorithm>
struct String : std::string {
 using std::string::string;
 String(const std::string& s):std::string(s){}
 String(uint32_t n):std::string(std::to_string(n)){}
 String(int n):std::string(std::to_string(n)){}
 String(unsigned long n):std::string(std::to_string(n)){}
 bool startsWith(const char* s) const {return rfind(s,0)==0;}
 bool endsWith(const char* s) const {size_t n=strlen(s);return size()>=n&&compare(size()-n,n,s)==0;}
 void trim(){auto a=find_first_not_of(" \r\n\t"); if(a==npos){clear();return;} auto b=find_last_not_of(" \r\n\t"); *this=substr(a,b-a+1);}
};
using std::min;
'''
HARNESS = r'''
#include <cassert>
#include <map>
#include <vector>
#include <memory>
#include <deque>
#include <iostream>
#include "gps_binary_protocol.h"
#include "p2p_transfer_checks.h"
#include "network_policy.h"
using Bytes=std::vector<uint8_t>;
struct Node {Bytes bytes;bool directory=false;};
std::map<std::string,std::shared_ptr<Node>> disk;
std::string failWrite,failRead,failOpen,failRenameFrom,failRemove,failSync,failPartialRead;size_t partialReadLimit=0;
uint64_t bytesRead=0,bytesWritten=0;
unsigned long clockNow=0;
unsigned long millis(){return ++clockNow;}
void delay(unsigned long n){clockNow+=n;}
void esp_task_wdt_reset(){}
void handleDTGps(){}
void logMsg(String){}
#define GPS_NETWORK_TRY_SEND(client,data,count) ((int)(client).write(data,count))
#include "network_io.h"
const char* FILE_READ="r"; const char* FILE_WRITE="w";const char* FILE_APPEND="a";
struct File {
 std::shared_ptr<Node> node; std::string filename;size_t pos=0,dirIndex=0;size_t cachedSize=0;bool wrote=false;
 operator bool() const{return bool(node);}
 size_t size(){return node?(wrote?node->bytes.size():cachedSize):0;}
 size_t position(){return pos;}
 int available(){return node?size()-pos:0;}
 String readString(){String s;while(available()){uint8_t c;if(read(&c,1)!=1)break;s+=(char)c;}return s;}
 size_t print(uint32_t value){auto s=std::to_string(value);return write((const uint8_t*)s.data(),s.size());}
 bool seek(size_t p){if(!node||p>size())return false;pos=p;return true;}
 bool isDirectory(){return node&&node->directory;}
 const char* name(){return filename.c_str()+filename.find_last_of('/')+1;}
 const char* path(){return filename.c_str();}
 File openNextFile(){
  if(!isDirectory())return {};
  size_t index=0;for(auto &item:disk){
   if(item.first.rfind(filename+"/",0)==0){
    if(index++==dirIndex){++dirIndex;return {item.second,item.first,0,0};}
   }
  }return {};
 }
 size_t read(uint8_t* out,size_t n){
  if(!node || filename==failRead)return 0;
  if(filename==failPartialRead){if(pos>=partialReadLimit)return 0;n=std::min(n,partialReadLimit-pos);}
  n=std::min(n,node->bytes.size()-pos);
  std::copy_n(node->bytes.data()+pos,n,out);pos+=n;bytesRead+=n;return n;
 }
 size_t write(const uint8_t* in,size_t n){
  if(!node)return 0;
  if(filename==failWrite && n)n--;
  wrote=true;
  if(node->bytes.size()<pos+n)node->bytes.resize(pos+n);
  std::copy_n(in,n,node->bytes.data()+pos);pos+=n;bytesWritten+=n;return n;
 }
 void flush(){}
 void close(){node.reset();}
};
struct FS {
 bool exists(const char* p){return disk.count(p);}
 bool mkdir(const char* p){disk[p]=std::make_shared<Node>();disk[p]->directory=true;return true;}
 File open(const char* p,const char* mode){
  if(p==failOpen)return {};
  if(mode[0]=='w'||(mode[0]=='a'&&!exists(p)))disk[p]=std::make_shared<Node>();
  if(!exists(p))return {};
  File f{disk[p],p,mode[0]=='a'?disk[p]->bytes.size():0,0};
  f.cachedSize=disk[p]->bytes.size();return f;
 }
 bool remove(const char* p){if(p==failRemove)return false;return disk.erase(p)>0;}
 bool rename(const char* a,const char* b){
  if(a==failRenameFrom)return false;
  if(!exists(a)||exists(b))return false;
  disk[b]=disk[a];disk.erase(a);return true;
 }
} SD;
bool fakeSync(const char* path){return path!=failSync && SD.exists(path);}
#define GPS_SD_SYNC fakeSync
const char *RELAY_LOG_FILE_BIN="/relay_log.bin";
#include "relay_transfer_storage.h"
void put(const char* path,Bytes bytes){disk[path]=std::make_shared<Node>(Node{bytes});}
Bytes packet(uint32_t seq,const char* src="EXCA01"){TelemetryPacketBinary p;initBinaryPacket(p,src,seq);p.timestamp=1800000000+seq;p.imei=123456789012345ULL;finalizeBinaryPacket(p);const auto* b=(const uint8_t*)&p;return Bytes(b,b+sizeof(p));}
Bytes joined(Bytes a,const Bytes& b){a.insert(a.end(),b.begin(),b.end());return a;}
struct IPAddress {
 uint8_t b[4]; IPAddress(int a=192,int c=168,int d=4,int e=1):b{(uint8_t)a,(uint8_t)c,(uint8_t)d,(uint8_t)e}{}
 uint8_t operator[](int i){return b[i];} String toString(){return "192.168.4.1";}
};
IPAddress excaIP;const uint16_t EXCA_PORT=5000;
struct {IPAddress gatewayIP(){return {};}} WiFi;
bool sdReady=true;int sdErrorCount=0;uint32_t statExcaRelayed=0;uint32_t relayBatchesThisSession=0;
void storageFault(const char*){sdReady=false;++sdErrorCount;}
Bytes wire;std::string startLine="START_BIN 0 66",readyLine="READY_BATCH_V1";
bool dropHeader=false,dropData=false,ackWriteFail=false,shortNetworkRead=false,dropConfirm=false;
int ackCount=0;bool connectedNow=true;
struct WiFiClient {
 std::deque<uint8_t> rx;
 bool connect(IPAddress,uint16_t,int32_t=1500){connectedNow=true;return true;}
 bool connected(){return connectedNow;}
 void stop(){connectedNow=false;}
 int available(){return rx.size();}
 void add(std::string s){for(auto c:s)rx.push_back(c);}
 size_t println(String s){
  if(s=="HELLO_BATCH_V1")add(readyLine+"\n");
  else if(s=="GET_BIN"){
   if(!dropHeader){add(startLine+"\n");if(!dropData)for(auto c:wire)rx.push_back(c);}
  }else if(s.startsWith("ACK ")){
   assert(!SD.exists(RELAY_JOURNAL_FILE));
   if(ackWriteFail)return 0;
   ++ackCount;
   if(!dropConfirm)add(std::string("COMMITTED_BIN ")+s.substr(4)+"\n");
  }
  return s.length()+2;
 }
 String readStringUntil(char end){std::string s;while(!rx.empty()){char c=rx.front();rx.pop_front();if(c==end)break;s+=c;}return s;}
 int read(uint8_t* out,int n){if(shortNetworkRead)return 0;int count=std::min(n,(int)rx.size());for(int i=0;i<count;i++){out[i]=rx.front();rx.pop_front();}return count;}
};
std::map<std::string,uint32_t> offsets;
std::vector<Bytes> published;
bool publishFail=false;
uint32_t readUint(const char* p,uint32_t fallback=0){return offsets.count(p)?offsets[p]:fallback;}
bool publishBinaryQueueChunk(const char* p,const char* off,int maxRecords){
 assert(maxRecords==16);
 if(publishFail)return false;
 assert(!SD.exists(RELAY_JOURNAL_FILE));
 auto &bytes=disk.at(p)->bytes;uint32_t start=offsets[off];
 uint32_t end=std::min((size_t)(start+maxRecords*66),bytes.size());
 published.emplace_back(bytes.begin()+start,bytes.begin()+end);offsets[off]=end;
 put(off,{});return true;
}
'''
source=(ROOT/'dt_binary/dt_binary.ino').read_text()
begin=source.index('bool waitTcpLine(')
end=source.index('// ================= COMPACTION',begin)
ACTUAL=source[begin:end]
pub_begin=source.index('String nextRelayBatchPath() {')
pub_end=source.index('// ================= FAIR BACKLOG DRAIN ROUTINE', pub_begin)
ACTUAL += source[pub_begin:pub_end]
TESTS=r'''
void reset(){disk.clear();failWrite.clear();failRead.clear();failOpen.clear();failRenameFrom.clear();failRemove.clear();failSync.clear();failPartialRead.clear();partialReadLimit=0;clockNow=0;ackCount=0;statExcaRelayed=0;sdReady=true;wire=packet(2);readyLine="READY_BATCH_V1";startLine="START_BIN 0 66";dropHeader=false;dropData=false;ackWriteFail=false;shortNetworkRead=false;dropConfirm=false;bytesRead=bytesWritten=0;offsets.clear();published.clear();publishFail=false;}
int batches(){int n=0;for(auto &p:disk)if(p.first.rfind("/relay_batches/",0)==0&&p.first.find(".off")==std::string::npos)++n;return n;}
bool commit(Bytes data){assert(recoverRelayTransfer());put(RELAY_RECEIVE_FILE,data);return commitReceivedRelay(data.size());}
void expectQueued(Bytes data){for(auto &p:disk)if(p.first.rfind("/relay_batches/",0)==0&&p.second->bytes==data)return;assert(false);}
int main(){
 uint32_t a,b;
 assert(parseBinaryTransferStart("START_BIN 66 198",66,a,b)&&a==66&&b==198);
 for(auto s:{"START_BIN 132 66","START_BIN 0 67","START_BIN 0 0","START_BIN -66 132","START_BIN 0 4294967296","START_BIN 0 66 junk","START_BIN","START_BIN 0"})assert(!parseBinaryTransferStart(s,66,a,b));
 assert(isExactBinaryTransferAck("ACK 198",198));
 for(auto s:{"OK","ACK","ACK 66","ACK 198 junk","ACK -198","ACK 4294967296"})assert(!isExactBinaryTransferAck(s,198));
 std::cout<<"Header/ACK validation passed\n";
 reset();assert(transferOneExcaBatch(millis())==EXCA_BATCH_COMMITTED);assert(ackCount==1&&batches()==1);expectQueued(packet(2));
 // Repeating a committed batch, including after MQTT removed its queue file.
 assert(transferOneExcaBatch(millis())==EXCA_BATCH_COMMITTED);assert(batches()==1);
 publishRelayBatchFiles();assert(batches()==0&&published.size()==1);
 assert(transferOneExcaBatch(millis())==EXCA_BATCH_COMMITTED);assert(batches()==0);
 // An ACK-lost final short batch may grow before retry: only append its suffix.
 reset();assert(commit(packet(1)));assert(commit(joined(packet(1),packet(2))));assert(batches()==2);expectQueued(packet(1));expectQueued(packet(2));
 // Dedup state is per source; EXCA02 must not erase EXCA01 receipt.
 assert(commit(packet(1,"EXCA02")));assert(commit(joined(packet(1),packet(2))));assert(batches()==3);
 reset();wire[20]^=1;assert(!relayResultOk(transferOneExcaBatch(millis())));assert(!ackCount&&!batches());
 reset();startLine="START_BIN 132 66";assert(!relayResultOk(transferOneExcaBatch(millis())));
 reset();startLine="START_BIN 0 16962";assert(!relayResultOk(transferOneExcaBatch(millis())));assert(!batches());
 reset();startLine="NO_DATA";assert(transferOneExcaBatch(millis())==EXCA_BATCH_EMPTY);
 reset();dropHeader=true;assert(!relayResultOk(transferOneExcaBatch(millis())));
 reset();dropData=true;assert(!relayResultOk(transferOneExcaBatch(millis())));
 reset();shortNetworkRead=true;assert(!relayResultOk(transferOneExcaBatch(millis())));
 reset();failWrite=RELAY_RECEIVE_FILE;assert(!relayResultOk(transferOneExcaBatch(millis())));assert(!ackCount);
 reset();failOpen=RELAY_RECEIVE_FILE;assert(!relayResultOk(transferOneExcaBatch(millis())));
 reset();failWrite=RELAY_BATCH_WORK;assert(!relayResultOk(transferOneExcaBatch(millis())));assert(!ackCount&&SD.exists(RELAY_JOURNAL_FILE)&&SD.exists(RELAY_RECEIVE_FILE));failWrite.clear();assert(recoverRelayTransfer());assert(batches()==1);
 reset();failRead=RELAY_BATCH_WORK;assert(!relayResultOk(transferOneExcaBatch(millis())));assert(!ackCount);failRead.clear();assert(recoverRelayTransfer());assert(batches()==1);
 reset();failRenameFrom=RELAY_BATCH_WORK;assert(!relayResultOk(transferOneExcaBatch(millis())));assert(!ackCount);failRenameFrom.clear();assert(recoverRelayTransfer());assert(batches()==1);
 reset();failRenameFrom=RELAY_SEEN_WORK;assert(!relayResultOk(transferOneExcaBatch(millis())));assert(batches()==1&&!ackCount);failRenameFrom.clear();assert(recoverRelayTransfer());assert(batches()==1);
 reset();failRemove=RELAY_JOURNAL_FILE;assert(!relayResultOk(transferOneExcaBatch(millis())));assert(!ackCount&&batches()==1);publishRelayBatchFiles();assert(published.empty());failRemove.clear();assert(recoverRelayTransfer());assert(batches()==1);
 reset();ackWriteFail=true;assert(!relayResultOk(transferOneExcaBatch(millis())));assert(batches()==1);ackWriteFail=false;assert(transferOneExcaBatch(millis())==EXCA_BATCH_COMMITTED);assert(batches()==1);
 reset();dropConfirm=true;assert(!relayResultOk(transferOneExcaBatch(millis())));assert(batches()==1);dropConfirm=false;assert(transferOneExcaBatch(millis())==EXCA_BATCH_COMMITTED);assert(batches()==1);
 reset();readyLine="READY_BIN";assert(!relayResultOk(transferOneExcaBatch(millis())));assert(!batches());
 reset();readyLine="BUSY";assert(!relayResultOk(transferOneExcaBatch(millis())));
 reset();assert(commit(joined(packet(1),packet(1,"EXCA02")))==false);assert(!batches());
 // The session never harvests an unbounded backlog: four connections maximum.
 reset();assert(transferFromExcaBinary()==EXCA_BATCH_COMMITTED);assert(ackCount==4&&batches()==1);
 reset();assert(!relayResultOk(transferOneExcaBatch(millis()-RELAY_SESSION_BUDGET_MS)));assert(!batches());
 // Exactly 256 records are accepted, independently of older queued files.
 reset();wire.clear();for(uint32_t i=1;i<=256;++i)wire=joined(wire,packet(i));startLine="START_BIN 0 16896";assert(transferOneExcaBatch(millis())==EXCA_BATCH_COMMITTED);assert(batches()==1);
 // Receipt replacement interrupted after moving its old version to backup.
 reset();assert(commit(packet(1)));failRenameFrom=RELAY_SEEN_WORK;assert(!commit(packet(2)));assert(SD.exists(RELAY_JOURNAL_FILE));failRenameFrom.clear();assert(recoverRelayTransfer());assert(batches()==2);assert(commit(packet(2)));assert(batches()==2);
 // A short manifest write must not make a transaction visible.
 reset();failWrite=RELAY_JOURNAL_TEMP;assert(!relayResultOk(transferOneExcaBatch(millis())));assert(!ackCount&&!batches()&&!SD.exists(RELAY_JOURNAL_FILE));
 reset();failSync=RELAY_BATCH_WORK;assert(!relayResultOk(transferOneExcaBatch(millis())));assert(!ackCount&&SD.exists(RELAY_JOURNAL_FILE));failSync.clear();assert(recoverRelayTransfer());assert(batches()==1);
 reset();readyLine="BUSY";assert(transferOneExcaBatch(millis())==EXCA_BATCH_BUSY);
 reset();readyLine="STORAGE_ERROR";assert(transferOneExcaBatch(millis())==EXCA_BATCH_STORAGE_ERROR);
 reset();dropHeader=true;assert(transferOneExcaBatch(millis())==EXCA_BATCH_TIMEOUT);
 reset();startLine="START_BIN 0 67";assert(transferOneExcaBatch(millis())==EXCA_BATCH_PROTOCOL_ERROR);
 reset();Bytes twenty;for(uint32_t i=1;i<=20;++i)twenty=joined(twenty,packet(i));assert(commit(twenty));assert(publishRelayBatchFiles());assert(batches()==1&&published.size()==1&&published[0].size()==16*66);assert(publishRelayBatchFiles());assert(batches()==0&&published[1].size()==4*66);assert(commit(twenty)&&batches()==0);
 // Journal or stage corruption blocks publication/recovery, rather than ACKing.
 reset();failWrite=RELAY_BATCH_WORK;assert(!relayResultOk(transferOneExcaBatch(millis())));failWrite.clear();disk[RELAY_JOURNAL_FILE]->bytes[0]^=1;assert(!recoverRelayTransfer());publishRelayBatchFiles();assert(published.empty());
 reset();failWrite=RELAY_BATCH_WORK;assert(!relayResultOk(transferOneExcaBatch(millis())));failWrite.clear();disk[RELAY_RECEIVE_FILE]->bytes[0]^=1;assert(!recoverRelayTransfer());
 // Existing queue size must not affect bytes read/written by a new commit.
 reset();assert(commit(packet(2)));auto smallReads=bytesRead,smallWrites=bytesWritten;
 reset();put(RELAY_LOG_FILE_BIN,Bytes(10*1024*1024,0));assert(commit(packet(2)));assert(bytesRead==smallReads&&bytesWritten==smallWrites);
 // A broker failure preserves its batch; a success removes only that batch.
 reset();assert(commit(packet(2)));publishFail=true;publishRelayBatchFiles();assert(batches()==1);publishFail=false;publishRelayBatchFiles();assert(batches()==0&&published.size()==1&&published[0]==packet(2));
 std::cout<<"Batch receive, lost-ACK dedup, overlap, per-source receipts, session limits, journal recovery, corruption, SD faults and MQTT queue tests passed\n";
 std::cout<<"New commit I/O independent of a 10 MiB legacy backlog: passed\n";
}
'''
def run():
    with tempfile.TemporaryDirectory(prefix='gps-relay-') as tmp:
        tmp=Path(tmp)
        (tmp/'Arduino.h').write_text(ARDUINO)
        (tmp/'test.cpp').write_text(HARNESS+ACTUAL+TESTS)
        subprocess.run(['clang++','-std=c++17','-fsanitize=address,undefined','-I',str(tmp),'-I',str(ROOT/'dt_binary'),str(tmp/'test.cpp'),'-o',str(tmp/'test')],check=True)
        subprocess.run([str(tmp/'test')],check=True)


if __name__ == "__main__":
    run()
