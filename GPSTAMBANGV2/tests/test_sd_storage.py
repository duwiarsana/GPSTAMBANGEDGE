"""Fault-injection tests for actual SD helpers and both queue publishers.
Physical SD/FAT power-loss behavior still needs device testing.
"""
from pathlib import Path
import subprocess
import tempfile
from test_relay_transfer import ARDUINO, HARNESS, ROOT

COMMON = HARNESS[:HARNESS.index('struct IPAddress')]
STORAGE = r'''
bool failTruncate=false;
bool fakeTruncate(const char *path,uint32_t n){if(failTruncate||!SD.exists(path)||disk[path]->bytes.size()<n)return false;disk[path]->bytes.resize(n);return true;}
#undef GPS_SD_TRUNCATE
#define GPS_SD_TRUNCATE fakeTruncate
#include "sd_safe_storage.h"
bool ready=true;
Bytes records(uint32_t n){Bytes b;for(uint32_t i=1;i<=n;++i)b=joined(b,packet(i));return b;}
uint32_t value(const char *p){uint32_t v;assert(storageReadUint(p,v));return v;}
void clearFaults(){failWrite.clear();failRead.clear();failOpen.clear();failRenameFrom.clear();failRemove.clear();failSync.clear();failPartialRead.clear();partialReadLimit=0;failTruncate=false;}
void reset(){disk.clear();clearFaults();clockNow=0;bytesRead=bytesWritten=0;ready=true;}
void setup(){reset();put("/log",records(150));assert(storageWriteUint("/mqtt",120*66));assert(storageWriteUint("/dt",100*66));}
int serviceCalls=0;
void appendDuringCopy(){if(++serviceCalls==2)assert(storageAppendPacket("/log",*reinterpret_cast<const TelemetryPacketBinary*>(packet(151).data())));}
void storageFailureDuringCopy(){ready=false;}
bool compact(void(*service)()=nullptr){uint32_t targets[]={20*66,0};return storageCompactQueue("/log","/temp","/mqtt","/dt",100*66,targets,service,ready);}
void expectCompacted(){assert(disk["/log"]->bytes==Bytes(records(150).begin()+100*66,records(150).end()));}
'''
# Avoid iterator lifetime mistakes in the test itself: use a stable expected buffer.
STORAGE=STORAGE.replace('assert(disk["/log"]->bytes==Bytes(records(150).begin()+100*66,records(150).end()));','auto b=records(150);assert(disk["/log"]->bytes==Bytes(b.begin()+100*66,b.end()));')
TESTS = r'''
int main(){
 reset();assert(storageWriteUint("/meta",UINT32_MAX));assert(value("/meta")==UINT32_MAX);
 assert(storageWriteUint("/meta",3000000000UL));assert(value("/meta")==3000000000UL);
 for(auto s:{"","-1","+1","12abc","4294967296"}){put("/bad",Bytes(s,s+strlen(s)));uint32_t v;assert(!storageReadUint("/bad",v));}
 reset();assert(storageWriteUint("/meta",66));failWrite="/meta.next";assert(!storageWriteUint("/meta",132));assert(value("/meta")==66);
 clearFaults();failRenameFrom="/meta.next";assert(!storageWriteUint("/meta",132));assert(value("/meta")==66);
 clearFaults();assert(SD.rename("/meta","/meta.bak"));assert(storageRecoverUint("/meta"));assert(value("/meta")==66);
 assert(SD.rename("/meta","/meta.bak"));put("/meta",Bytes{'1','3','2'});assert(storageRecoverUint("/meta"));assert(value("/meta")==132);
 // Corrupt installed metadata does not cause its valid backup to be removed.
 assert(SD.rename("/meta","/meta.bak"));put("/meta",Bytes{'x'});assert(!storageRecoverUint("/meta"));assert(SD.exists("/meta.bak"));
 reset();assert(storageWriteUint("/meta",66));failSync="/meta.next";assert(!storageWriteUint("/meta",132));assert(value("/meta")==66);
 reset();assert(storageWriteUint("/meta",123456));failPartialRead="/meta";partialReadLimit=2;uint32_t partialValue;assert(!storageReadUint("/meta",partialValue));
 reset();assert(storageWriteUint("/meta",6600));disk["/meta"]->bytes[4]^=1;uint32_t corruptValue;assert(!storageReadUint("/meta",corruptValue));
 reset();auto legacyMax=std::string("4294967295");put("/meta",Bytes(legacyMax.begin(),legacyMax.end()));assert(value("/meta")==UINT32_MAX);
 // Legacy decimals continue to read and migrate on the next successful write.
 reset();put("/meta",Bytes{'6','6','0','0'});assert(value("/meta")==6600);assert(storageWriteUint("/meta",13200));assert(disk["/meta"]->bytes.size()==sizeof(StorageUintCheckpoint));assert(value("/meta")==13200);
 std::cout<<"Metadata: strict uint32, checked writes, rename failures and checkpoint recovery passed\n";
 reset();auto p=packet(1);TelemetryPacketBinary pkt;memcpy(&pkt,p.data(),sizeof(pkt));assert(storageAppendPacket("/log",pkt));
 auto old=disk["/log"]->bytes;failWrite="/log";assert(!storageAppendPacket("/log",pkt));assert(disk["/log"]->bytes==old);
 failTruncate=true;assert(!storageAppendPacket("/log",pkt));assert(disk["/log"]->bytes.size()==131);clearFaults();assert(storageRepairTail("/log"));assert(disk["/log"]->bytes==old);
 failRead="/log";assert(!storageAppendPacket("/log",pkt));assert(disk["/log"]->bytes==old);clearFaults();
 disk["/log"]->bytes[12]^=1;auto corrupt=disk["/log"]->bytes;assert(!storageRepairTail("/log"));assert(disk["/log"]->bytes==corrupt);
 reset();put("/log",records(20));assert(storageEnsureSequence("/seq","/log"));assert(value("/seq")==20);assert(storageWriteUint("/seq",5));assert(storageEnsureSequence("/seq","/log"));assert(value("/seq")==20);assert(storageWriteUint("/seq",30));assert(storageEnsureSequence("/seq","/log"));assert(value("/seq")==30);
 std::cout<<"Append: read-back, short-write rollback, incomplete-tail recovery and corrupt-record preservation passed\n";
 setup();serviceCalls=0;assert(compact(appendDuringCopy));auto expected=records(150);expected=Bytes(expected.begin()+100*66,expected.end());expected=joined(expected,packet(151));assert(disk["/log"]->bytes==expected);assert(value("/mqtt")==20*66&&value("/dt")==0);assert(!SD.exists(STORAGE_COMPACT_JOURNAL));
 setup();failSync="/temp";assert(!compact());clearFaults();assert(disk["/log"]->bytes==records(150));assert(!SD.exists(STORAGE_COMPACT_JOURNAL));
 setup();failPartialRead="/log";partialReadLimit=100*66+33;assert(!compact());assert(disk["/log"]->bytes==records(150));clearFaults();
 // Stop at every destructive transition; recovery must use fixed target offsets.
 for(int fault=0;fault<10;++fault){
  setup();
  switch(fault){
   case 0:failWrite="/temp";break;
   case 1:failRead="/temp";break;
   case 2:failWrite=STORAGE_COMPACT_NEXT;break;
   case 3:failRenameFrom=STORAGE_COMPACT_NEXT;break;
   case 4:failRenameFrom="/log";break;
   case 5:failRenameFrom="/temp";break;
   case 6:failWrite="/mqtt.next";break;
   case 7:failWrite="/dt.next";break;
   case 8:failRemove="/log.swap";break;
   case 9:failRemove=STORAGE_COMPACT_JOURNAL;break;
  }
  assert(!compact());bool pending=SD.exists(STORAGE_COMPACT_JOURNAL);clearFaults();
  assert(storageRecoverCompaction());assert(storageRecoverCompaction());
  if(pending){expectCompacted();assert(value("/mqtt")==20*66&&value("/dt")==0);}
  else{assert(disk["/log"]->bytes==records(150));assert(value("/mqtt")==120*66&&value("/dt")==100*66);}
  assert(!SD.exists("/log.swap")&&!SD.exists(STORAGE_COMPACT_JOURNAL));
 }
 setup();assert(!compact(storageFailureDuringCopy));assert(disk["/log"]->bytes==records(150));assert(!SD.exists(STORAGE_COMPACT_JOURNAL));
 // Recovery must stop rather than remove the only good copy if candidate corrupts.
 setup();failWrite="/mqtt.next";assert(!compact());clearFaults();disk["/log"]->bytes[0]^=1;assert(!storageRecoverCompaction());assert(SD.exists("/log.swap")&&SD.exists(STORAGE_COMPACT_JOURNAL));
 setup();disk["/log"]->bytes[101*66]^=1;auto before=disk["/log"]->bytes;assert(!compact());assert(disk["/log"]->bytes==before&&!SD.exists(STORAGE_COMPACT_JOURNAL));
 setup();failRenameFrom="/temp";assert(!compact());clearFaults();disk[STORAGE_COMPACT_JOURNAL]->bytes[0]^=1;assert(!storageRecoverCompaction());assert(SD.exists("/log.swap"));
 reset();put("/log",records(100));assert(storageWriteUint("/off",6600));uint32_t target=0;assert(storageCompactQueue("/log","/temp","/off",nullptr,6600,&target,nullptr,ready));assert(disk["/log"]->bytes.empty()&&value("/off")==0);
 reset();put("/temp",packet(1));assert(!storageCleanupCompactionWork("/log","/temp"));assert(SD.exists("/temp"));put("/log",packet(1));assert(storageCleanupCompactionWork("/log","/temp"));assert(!SD.exists("/temp"));put("/log.swap",packet(1));assert(!storageCleanupCompactionWork("/log","/temp"));assert(SD.exists("/log.swap"));
 std::cout<<"Compaction: concurrent GPS append, 10 failure boundaries, repeat recovery, corrupt candidates/journal and empty result passed\n";
}
'''

def compile_run(code, include, label):
    with tempfile.TemporaryDirectory(prefix='gps-sd-') as td:
        td=Path(td)
        (td/'Arduino.h').write_text(ARDUINO)
        (td/'test.cpp').write_text(code)
        subprocess.run(['clang++','-std=c++17','-fsanitize=address,undefined','-I',str(td),'-I',str(include),'-I',str(ROOT/'dt_binary'),str(td/'test.cpp'),'-o',str(td/'test')],check=True)
        subprocess.run([str(td/'test')],check=True)
        print(label)

PUBLISH = r'''
bool sdReady=true;int sdErrorCount=0;
const char *DT_OFFSET_FILE="/dt";
uint32_t statChunksUploaded=0;
constexpr int BULK_PUBLISH_RECORDS=16;
void storageFault(const char*){sdReady=false;++sdErrorCount;}
uint32_t readUint(const char* p,uint32_t fallback=0){if(!storageRecoverUint(p)){storageFault(p);return fallback;}if(!SD.exists(p))return fallback;uint32_t v;if(!storageReadUint(p,v)){storageFault(p);return fallback;}return v;}
bool writeUint(const char* p,uint32_t v){if(!sdReady)return false;if(!storageWriteUint(p,v)){storageFault(p);return false;}return true;}
void handleGPS(){}
struct {bool connected(){return true;}} mqtt;
bool connectMQTT(){return true;}
int publishedRecords=0;bool ack=true,failCheckpointAfterAck=false;
bool publishBinaryBulkWithAck(const uint8_t*,size_t bytes,const String&,int){publishedRecords+=bytes/66;if(failCheckpointAfterAck)failWrite="/off.next";return ack;}
'''
PUB_TEST = r'''
void pubSetup(){reset();sdReady=true;sdErrorCount=0;publishedRecords=0;ack=true;failCheckpointAfterAck=false;put("/log",records(20));assert(storageWriteUint("/off",0));assert(storageWriteUint("/dt",0));}
int main(){
 pubSetup();assert(publishBinaryQueueChunk("/log","/off",20));assert(publishedRecords==20&&value("/off")==1320);
 pubSetup();ack=false;assert(!publishBinaryQueueChunk("/log","/off",20));assert(value("/off")==0);
 pubSetup();failCheckpointAfterAck=true;assert(!publishBinaryQueueChunk("/log","/off",20));assert(!sdReady&&value("/off")==0);assert(disk["/log"]->bytes==records(20));
 pubSetup();disk["/log"]->bytes[3*66]^=1;assert(!publishBinaryQueueChunk("/log","/off",20));assert(publishedRecords==0&&value("/off")==0&&!sdReady);
 pubSetup();failRead="/log";assert(!publishBinaryQueueChunk("/log","/off",20));assert(!publishedRecords&&!sdReady&&value("/off")==0);
 pubSetup();assert(storageWriteUint("/off",1321));assert(!publishBinaryQueueChunk("/log","/off",20));assert(!publishedRecords&&!sdReady);
 pubSetup();assert(storageWriteUint("/off",1980));assert(!publishBinaryQueueChunk("/log","/off",20));assert(!publishedRecords&&!sdReady);
 pubSetup();failPartialRead="/log";partialReadLimit=33;assert(!publishBinaryQueueChunk("/log","/off",20));assert(!publishedRecords&&!sdReady);
 pubSetup();disk["/log"]->bytes.push_back(1);assert(!publishBinaryQueueChunk("/log","/off",20));assert(!publishedRecords&&!sdReady);
 std::cout<<"Queue publisher: ACK/checkpoint failure, corrupt/short reads and invalid boundaries preserve queued data\n";
}
'''

def run():
    for name in ('sd_safe_storage.h','sd_truncate_adapter.h'):
        assert (ROOT/'exca_binary'/name).read_bytes()==(ROOT/'dt_binary'/name).read_bytes()
    compile_run(COMMON+STORAGE+TESTS, ROOT/'dt_binary', 'SD helper fault-injection tests passed')
    for unit in ('exca','dt'):
        s=(ROOT/f'{unit}_binary/{unit}_binary.ino').read_text()
        a=s.index('bool publishBinaryQueueChunk(')
        b=s.index('\nbool hasUploadBacklog()',a) if unit=='exca' else s.index('// Publish committed batch files',a)
        compile_run(COMMON+STORAGE+PUBLISH+s[a:b]+PUB_TEST,ROOT/f'{unit}_binary',f'{unit}: actual queue publisher passed')
    # Exercise the production POSIX truncate adapter on real host files as well.
    native=r'''
#include <cstdint>
#include <string>
#include <cassert>
std::string mountRoot;
#define GPS_SD_MOUNTPOINT mountRoot.c_str()
#include "sd_truncate_adapter.h"
int main(int argc,char** argv){assert(argc==2);mountRoot=argv[1];auto path=mountRoot+"/log";FILE* f=fopen(path.c_str(),"wb");assert(f);const char* s="abcdefgh";assert(fwrite(s,1,8,f)==8);assert(fclose(f)==0);assert(storageSyncFile("/log"));assert(!storageSyncFile("/missing"));assert(storageTruncateFile("/log",3));struct stat st;assert(stat(path.c_str(),&st)==0&&st.st_size==3);assert(!storageTruncateFile("/missing",3));}
'''
    with tempfile.TemporaryDirectory(prefix='gps-posix-') as td:
        td=Path(td);(td/'test.cpp').write_text(native)
        subprocess.run(['clang++','-std=c++17','-I',str(ROOT/'dt_binary'),str(td/'test.cpp'),'-o',str(td/'test')],check=True)
        subprocess.run([str(td/'test'),str(td)],check=True)
    print('Production truncate/fsync adapter: real host-file test passed')

if __name__=='__main__':
    run()
