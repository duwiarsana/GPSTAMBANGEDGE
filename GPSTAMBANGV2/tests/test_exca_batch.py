"""Exercise the actual EXCA sender and durable relay offset with host fault injection."""
from pathlib import Path
import subprocess
import tempfile
from test_relay_transfer import ARDUINO, HARNESS, ROOT

# Reuse the fake filesystem and real packet protocol; replace the DT network peer.
COMMON = HARNESS[:HARNESS.index('struct IPAddress')]
SENDER = r'''
const char *DT_OFFSET_FILE="/dt_offset.txt",*LOG_FILE_BIN="/gps_log.bin";
#include "relay_offset_storage.h"
constexpr int LED_TRANSFER=13,HIGH=1,LOW=0,WL_CONNECTED=3;
void digitalWrite(int,int){}
bool busy=false;bool sdReady=true;bool networkSwitching=false;
bool isInternetWifi(){return false;}
struct {int status(){return 0;}} WiFi;
struct {bool connected(){return false;}} mqtt;
void handleGPS(){}
uint32_t readUint(const char *p,uint32_t fallback=0){uint32_t value;return storageReadUint(p,value)?value:fallback;}
bool writeUint(const char *p,uint32_t v){assert(std::string(p)==DT_OFFSET_FILE);return writeRelayOffset(v);}
struct PeerState {
 std::deque<char> rx;
 Bytes sent;
 std::vector<std::string> lines;
 uint32_t end=0,expected=0;
 bool online=true,wrongAck=false,noAck=false,shortWrite=false,queuedAck=false;
};
struct WiFiClient {
 std::shared_ptr<PeerState> state=std::make_shared<PeerState>();
 WiFiClient(){add("HELLO_BATCH_V1\nGET_BIN\n");}
 void add(std::string s){for(auto c:s)state->rx.push_back(c);}
 bool connected(){return state->online;}
 int available(){return state->rx.size();}
 String readStringUntil(char end){String s;while(available()){char c=state->rx.front();state->rx.pop_front();if(c==end)break;s+=c;}return s;}
 int read(uint8_t* out,int n){int count=std::min(n,(int)state->rx.size());for(int i=0;i<count;++i){out[i]=state->rx.front();state->rx.pop_front();}return count;}
 size_t println(String s){state->lines.push_back(s);return s.length()+2;}
 size_t printf(const char*,uint32_t a,uint32_t b){state->end=b;state->expected=b-a;return 1;}
 size_t write(const uint8_t *b,size_t n){
  if(state->shortWrite)return n-1;
  state->sent.insert(state->sent.end(),b,b+n);
  if(state->sent.size()==state->expected&&!state->queuedAck){
   state->queuedAck=true;
   if(!state->noAck)add("ACK "+std::to_string(state->end+(state->wrongAck?66:0))+"\n");
  }return n;
 }
 void flush(){}
 void stop(){state->online=false;}
};
'''
source = (ROOT/'exca_binary/exca_binary.ino').read_text()
begin = source.index('bool waitTcpMsg(')
end = source.index('// ================= LED STATE', begin)
ACTUAL = source[begin:end]
TESTS = r'''
void reset(){disk.clear();failWrite.clear();failRead.clear();failOpen.clear();failRenameFrom.clear();failRemove.clear();clockNow=0;busy=false;bytesRead=bytesWritten=0;}
Bytes records(uint32_t n){Bytes b;for(uint32_t i=1;i<=n;++i)b=joined(b,packet(i));return b;}
void putOffset(uint32_t n){assert(writeRelayOffset(n));}
int main(){
 reset();put(LOG_FILE_BIN,records(600));putOffset(0);
 WiFiClient first;handleClient(first);assert(first.state->sent.size()==16896);assert(readUint(DT_OFFSET_FILE)==16896);assert(first.state->lines.back()=="COMMITTED_BIN 16896");
 WiFiClient second;handleClient(second);assert(second.state->sent.size()==16896);assert(readUint(DT_OFFSET_FILE)==33792);
 WiFiClient third;handleClient(third);assert(third.state->sent.size()==88*66);assert(readUint(DT_OFFSET_FILE)==600*66);
 WiFiClient empty;handleClient(empty);assert(empty.state->sent.empty()&&empty.state->lines.back()=="NO_DATA");
 reset();put(LOG_FILE_BIN,records(300));putOffset(0);WiFiClient bad;bad.state->wrongAck=true;handleClient(bad);assert(readUint(DT_OFFSET_FILE)==0);
 WiFiClient lost;lost.state->noAck=true;handleClient(lost);assert(readUint(DT_OFFSET_FILE)==0);
 WiFiClient partial;partial.state->shortWrite=true;handleClient(partial);assert(readUint(DT_OFFSET_FILE)==0);
 reset();put(LOG_FILE_BIN,Bytes(67,0));putOffset(0);WiFiClient invalid;handleClient(invalid);assert(invalid.state->sent.empty()&&readUint(DT_OFFSET_FILE)==0);
 reset();put(LOG_FILE_BIN,records(1));putOffset(0);WiFiClient old;old.state->rx.clear();old.add("HELLO_BIN\nGET_BIN\n");handleClient(old);assert(old.state->sent.empty());
 reset();put(LOG_FILE_BIN,joined(packet(1),packet(2,"EXCA02")));putOffset(0);WiFiClient src1;handleClient(src1);assert(src1.state->sent.size()==66&&readUint(DT_OFFSET_FILE)==66);WiFiClient src2;handleClient(src2);assert(src2.state->sent.size()==66&&readUint(DT_OFFSET_FILE)==132);
 // Offset cannot be confirmed if the durable checkpoint failed.
 reset();put(LOG_FILE_BIN,records(1));putOffset(0);failWrite=RELAY_OFFSET_NEXT;WiFiClient sdFail;handleClient(sdFail);assert(readUint(DT_OFFSET_FILE)==0);assert(sdFail.state->lines.back()!="COMMITTED_BIN 66");
 // Interrupted checkpoint before installing the new file restores old offset.
 reset();putOffset(66);assert(SD.rename(DT_OFFSET_FILE,RELAY_OFFSET_BACKUP));assert(recoverRelayOffset());assert(readUint(DT_OFFSET_FILE)==66);
 // Interrupted checkpoint after installing the new file keeps the new offset.
 reset();putOffset(66);assert(SD.rename(DT_OFFSET_FILE,RELAY_OFFSET_BACKUP));auto text=std::string("132");put(DT_OFFSET_FILE,Bytes(text.begin(),text.end()));assert(recoverRelayOffset());assert(readUint(DT_OFFSET_FILE)==132&&!SD.exists(RELAY_OFFSET_BACKUP));
 reset();putOffset(66);failRenameFrom=RELAY_OFFSET_NEXT;assert(!writeRelayOffset(132));assert(readUint(DT_OFFSET_FILE)==66);
 std::cout<<"EXCA: 256/256/88 record boundaries, resume, strict ACK, link/write failures, protocol mismatch and offset recovery passed\n";
}
'''

def run():
    with tempfile.TemporaryDirectory(prefix='gps-exca-batch-') as tmp:
        tmp=Path(tmp)
        (tmp/'Arduino.h').write_text(ARDUINO)
        (tmp/'test.cpp').write_text(COMMON+SENDER+ACTUAL+TESTS)
        subprocess.run(['clang++','-std=c++17','-fsanitize=address,undefined','-I',str(tmp),'-I',str(ROOT/'exca_binary'),'-I',str(ROOT/'dt_binary'),str(tmp/'test.cpp'),'-o',str(tmp/'test')],check=True)
        subprocess.run([str(tmp/'test')],check=True)

if __name__ == '__main__':
    run()
