"""Host regression test of the actual GPS frame-handling code using fake UART/SD/MQTT.
Does not replace ESP32 or physical storage/network tests.
Run: python3 GPSTAMBANGV2/tests/test_publish_boundary.py
"""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
COMMON = r'''
#include <cassert>
#include <cstdint>
#include <cstddef>
#include <string>
#include <map>
#include <deque>
#include <iostream>
struct String {
 template<class T> String(T) {} String() {}
 template<class T> String(T, int) {}
 String operator+(const String&) const { return {}; }
};
String operator+(const char*, const String&) { return {}; }
void logMsg(String) {}
constexpr int HIGH=1, LOW=0, HEX=16, WL_CONNECTED=3, FILE_READ=0;
void digitalWrite(int,int) {}
unsigned long millis() { return 100; }
struct TelemetryPacketBinary { uint8_t input_status=0, ignition=0; char rest[64]{}; };
static_assert(sizeof(TelemetryPacketBinary)==66);
std::map<std::string,uint32_t> offsets;
uint32_t stored=0; bool failStore=false, ackSuccess=true, inject=true;
int publishes=0, parsedCount=0;
uint32_t readUint(const char* p, uint32_t d=0) { return offsets.count(p)?offsets[p]:d; }
bool writeUint(const char* p,uint32_t v) { offsets[p]=v;return true; }
struct File { operator bool() const { return true; } uint32_t size(){return stored;} void close(){} };
struct { File open(const char*,int){return {};} } SD;
struct { int status(){return WL_CONNECTED;} } WiFi;
struct { bool connected(){return true;} } mqtt;
struct UART {
 std::deque<char> bytes;
 void add(const char* s){while(*s) bytes.push_back(*s++);}
 int available(){return bytes.size();}
 char read(){char c=bytes.front();bytes.pop_front();return c;}
} Serial2;
bool networkSwitching=false;bool isInternetWifi(){return true;}
bool sdReady=true;bool busy=false, excaTransferBusy=false, firstByteLogged=false, firstValidPktLogged=false;
unsigned long lastGpsByteTime=0,lastValidPktTime=0,ledLogTimer=0,ledGpsTimer=0;
uint32_t gpsByteCount=0,statLogged=0,statGpsLogged=0;
constexpr int LED_LOG=13,LED_GPS=13,BUF_SIZE=4096;
const char *MQTT_OFFSET_FILE="mqtt", *DT_OFFSET_FILE="dt";
const char *LOG_FILE_BIN="log", *DT_LOG_FILE_BIN="dtlog";
bool appendBinaryRecord(const TelemetryPacketBinary&){if(failStore)return false;stored+=66;return true;}
bool appendBinaryRecord(const char*,const TelemetryPacketBinary& p){return appendBinaryRecord(p);}
bool parseFrame(const char* s,TelemetryPacketBinary&){assert(std::string(s)=="{}");++parsedCount;return true;}
'''
for unit, handler, parser, reset, buf, length, brace, collecting, start, offset in [
    ('exca','handleGPS','parseGpsToBinary','resetParser','buf','bufLen','brace','collecting','startJson','mqtt'),
    ('dt','handleDTGps','parseDTGpsToBinary','resetGpsParser','gpsBuf','gpsBufLen','gpsBrace','gpsCollecting','gpsStartJson','dt'),
]:
    source=(ROOT/f'{unit}_binary/{unit}_binary.ino').read_text()
    begin=source.index(f'void {handler}() {{')
    end=source.index('  // 1. Reset parser',begin)
    # Exercise the actual UART loop and completed-frame handling; health timers excluded.
    body=source[begin:end]+'}\n'
    extra = ('clearState();excaTransferBusy=true;Serial2.add("{}");'
             'handleDTGps();assert(stored==66 && publishes==0);') if unit == 'dt' else ''
    harness=COMMON+f'''
char {buf}[BUF_SIZE]; int {length}=0,{brace}=0; bool {collecting}=false;
unsigned long {start}=0;
void {reset}(){{{length}=0;{brace}=0;{collecting}=false;}}
bool {parser}(const char* s,TelemetryPacketBinary& p){{return parseFrame(s,p);}}
void {handler}();
bool publishBinaryWithAck(const TelemetryPacketBinary&,int){{
 ++publishes;
 assert(busy);
 if(inject){{
  inject=false;
  Serial2.add("{{}}{{"); // one complete new frame, then half of the next
  {handler}();
 }}
 return ackSuccess;
}}
'''+body+f'''
void clearState(){{
 offsets.clear(); stored=0; publishes=0;parsedCount=0;busy=false;
 failStore=false;ackSuccess=true;inject=true;excaTransferBusy=false;Serial2.bytes.clear();{reset}();
}}
int main(){{
 // ACK for A must leave B queued, preserving a partial C in the parser.
 clearState();Serial2.add("{{}}");{handler}();
 assert(parsedCount==2 && stored==132 && publishes==1);
 assert(offsets["{offset}"]==66);
 assert({collecting} && {length}==1 && {brace}==1);
 Serial2.add("}}");{handler}();
 assert(parsedCount==3 && stored==198 && publishes==1);
 assert(offsets["{offset}"]==66 && !{collecting});
 // A failed ACK must not advance the queue.
 clearState();ackSuccess=false;Serial2.add("{{}}");{handler}();
 assert(stored==132 && offsets["{offset}"]==0 && publishes==1);
 // A failed append must not trigger direct publishing.
 clearState();failStore=true;Serial2.add("{{}}");{handler}();
 assert(stored==0 && publishes==0 && offsets["{offset}"]==0);
 // An existing backlog must remain queued rather than be skipped.
 clearState();stored=66;Serial2.add("{{}}");{handler}();
 assert(stored==132 && publishes==0 && offsets["{offset}"]==0);
 {extra}
 std::cout<<"{unit}: GPS/publish regression scenarios passed\\n";
}}
'''
    with tempfile.TemporaryDirectory(prefix='gps-boundary-') as tmp:
        cpp=Path(tmp)/'test.cpp';exe=Path(tmp)/'test'
        cpp.write_text(harness)
        subprocess.run(['clang++','-std=c++17',str(cpp),'-o',str(exe)],check=True)
        subprocess.run([str(exe)],check=True)
