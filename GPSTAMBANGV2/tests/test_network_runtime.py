"""Run real network policy/I/O/Wi-Fi helpers and fair drain with fake radios.
Includes a native socket backpressure check; does not benchmark ESP32 Wi-Fi.
"""
from pathlib import Path
import subprocess
import tempfile
from test_relay_transfer import ROOT, ARDUINO

BASE=r'''
#include <cassert>
#include <vector>
#include <deque>
#include <array>
#include <iostream>
#include "Arduino.h"
#include "network_policy.h"
uint32_t ticks=0;uint32_t millis(){return ticks;}
void delay(unsigned long n){ticks+=n;}
void esp_task_wdt_reset(){}
void logMsg(String){}
int gpsCalls=0;void gps(){++gpsCalls;}
void slowGps(){++gpsCalls;ticks+=100;}
'''
IO=r'''
struct FakeClient {
 std::string input,output;size_t pos=0;uint32_t lastRelease=0,step=0;size_t released=0;
 bool online=true,stalled=false,broken=false,partialThenStall=false;
 size_t maxWrite=3;
 bool connected(){return online;}
 int available(){if(!step)return input.size()-pos;if(uint32_t(ticks-lastRelease)>=step){lastRelease=ticks;if(released<input.size())++released;}return released>pos;}
 int read(uint8_t* out,int n){if(!available())return 0;out[0]=input[pos++];return n?1:0;}
 int rawSend(const uint8_t* p,size_t n){if(broken)return -1;if(stalled||(partialThenStall&&!output.empty()))return 0;n=std::min(n,maxWrite);output.append((const char*)p,n);return n;}
};
#define GPS_NETWORK_TRY_SEND(client,data,count) (client).rawSend(data,count)
#include "network_io.h"
class WiFiClient:public FakeClient {
public:
 bool stopped=false;
 virtual size_t write(const uint8_t* p,size_t n){return rawSend(p,n);}
 virtual size_t write(uint8_t p){return write(&p,1);}
 virtual void stop(){online=false;stopped=true;}
};
#include "cooperative_mqtt_client.h"
int main(){
 NetworkRetry r(10000,60000);assert(!r.due(9999)&&r.due(10000));
 r.fail(10000,0);assert(r.wait==10000&&!r.due(19999)&&r.due(20000));
 r.fail(20000,0);assert(r.wait==20000);r.fail(40000,0);assert(r.wait==40000);r.fail(80000,2000);assert(r.wait==60000);
 r.success(140000,5);assert(r.failures==0&&!r.due(140004)&&r.due(140005));
 r.success(UINT32_MAX-5,10);assert(!r.due(3)&&r.due(4));r.requestNow(123);assert(r.due(123));
 assert(networkRemaining(3,UINT32_MAX-5,10)==1&&networkRemaining(4,UINT32_MAX-5,10)==0);
 bool flag=false;{NetworkSwitchGuard g(flag);assert(flag);{NetworkSwitchGuard h(flag);assert(flag);}assert(flag);}assert(!flag);
 FakeClient c;c.input="READY_BATCH_V1\r\n";String line;assert(readNetworkLine(c,line,100,gps)&&line=="READY_BATCH_V1");
 ticks=0;c=FakeClient{};c.input="READY_BATCH_V1";c.online=false;assert(!readNetworkLine(c,line,100,gps)&&line.empty());
 ticks=0;c=FakeClient{};c.input="READY_BATCH_V1\n";c.step=10;assert(!readNetworkLine(c,line,50,gps)&&ticks<=51&&line.empty());
 ticks=0;c=FakeClient{};c.input=std::string(97,'x')+"\n";assert(!readNetworkLine(c,line,100,gps)&&line.empty());
 ticks=0;c=FakeClient{};c.input=std::string("ACK \0 66\n",10);assert(!readNetworkLine(c,line,100,gps));
 ticks=UINT32_MAX-10;c=FakeClient{};assert(!readNetworkLine(c,line,20,gps)&&uint32_t(ticks-(UINT32_MAX-10))<=21);
 uint8_t bytes[20]{};ticks=0;c=FakeClient{};assert(writeNetworkBytes(c,bytes,20,100,gps)==20&&c.output.size()==20);
 ticks=0;c=FakeClient{};assert(writeNetworkBytes(c,bytes,20,20,slowGps)==0&&c.output.empty());
 ticks=0;c=FakeClient{};c.stalled=true;int before=gpsCalls;assert(writeNetworkBytes(c,bytes,20,20,gps)==0&&ticks==20&&gpsCalls>before);
 ticks=0;c=FakeClient{};c.broken=true;assert(writeNetworkBytes(c,bytes,20,20,gps)==0&&ticks==0);
 ticks=0;CooperativeMqttClient mqtt;mqtt.partialThenStall=true;mqtt.setService(gps);assert(mqtt.write(bytes,20)==3&&mqtt.stopped&&ticks==NETWORK_TCP_CONNECT_MS);
 std::cout<<"Retry/backoff/rollover, whole-line deadlines, partial frames, bounded nonblocking writes and MQTT partial-packet close passed\n";
}
'''
WIFI=r'''
constexpr int WL_CONNECTED=3,WIFI_SCAN_RUNNING=-1,WIFI_SCAN_FAILED=-2;
struct Scan {String ssid;int rssi;int channel;std::array<uint8_t,6>bssid;};
struct {
 String current;bool connected=false,wrongJoin=false,joinFails=false,async=false,stuck=false,scanFails=false;
 int currentRssi=-60;
 std::vector<Scan> scans;int polls=0,beginCalls=0,disconnects=0,scanStops=0;bool erased=false,radioOff=false,resultsReady=false;
 std::array<uint8_t,6> beginBssid{};
 int status(){return connected?WL_CONNECTED:0;}
 String SSID(){return current;}
 int RSSI(){return currentRssi;}
 String SSID(int i){return scans.at(i).ssid;}
 int RSSI(int i){return scans.at(i).rssi;}
 int channel(int i){return scans.at(i).channel;}
 uint8_t* BSSID(int i){return scans.at(i).bssid.data();}
 void setSleep(bool){}
 bool disconnect(bool off,bool erase){++disconnects;radioOff|=off;erased|=erase;connected=false;current="";return true;}
 void begin(const char* s,const char*,int=0,const uint8_t* b=nullptr){++beginCalls;current=wrongJoin?"EXCA_WRONG_DATA":s;connected=!joinFails;if(b)std::copy_n(b,6,beginBssid.begin());}
 int scanNetworks(bool){polls=0;if(scanFails)return WIFI_SCAN_FAILED;if(!async)resultsReady=true;return async?WIFI_SCAN_RUNNING:scans.size();}
 int scanComplete(){++polls;if(scanFails)return WIFI_SCAN_FAILED;if(stuck||polls<3)return WIFI_SCAN_RUNNING;resultsReady=true;return scans.size();}
 void scanDelete(){if(resultsReady)for(auto& s:scans)s.bssid.fill(0xa5);resultsReady=false;}
} WiFi;
void esp_wifi_scan_stop(){++WiFi.scanStops;}
struct {int disconnects=0;void disconnect(){++disconnects;}} mqtt;
struct {int stops=0;void stop(){++stops;}} espClient;
bool ackReceived=true,networkSwitching=false;String lastAckMsgId="old";
struct WifiCredential{const char *ssid,*pass;};
WifiCredential wifiList[]={{"GATEWAY","test"},{"BACKUP","test"}};constexpr int wifiCount=2;
struct WifiCache{int index;uint8_t channel,bssid[6];};
bool cacheValid=false;int cacheSaves=0;
bool loadWifiCache(WifiCache& c){c.index=0;c.channel=6;memset(c.bssid,7,6);return cacheValid;}
void saveWifiCache(int,int,const uint8_t*){++cacheSaves;}
void serviceNetworkWait(){gps();}
#include "network_wifi.h"
const char* EXCA_PASS="test";
void handleDTGps(){gps();}
'''
WIFI_TEST=r'''
void reset(){WiFi={};ticks=0;gpsCalls=0;networkSwitching=false;cacheValid=false;cacheSaves=0;ackReceived=true;lastAckMsgId="old";skipWifiCacheOnce=false;}
void gateway(){WiFi.scans={{"EXCA01_DATA",-30,1,{1,2,3,4,5,6}},{"GATEWAY",-60,6,{6,5,4,3,2,1}}};}
int main(){
 reset();WiFi.connected=true;WiFi.current="EXCA01_DATA";gateway();assert(!isInternetWifi());assert(connectKnownInternet());assert(isInternetWifi()&&WiFi.current=="GATEWAY");assert(!WiFi.erased&&!WiFi.radioOff&&!ackReceived&&lastAckMsgId.empty()&&!networkSwitching);
 reset();WiFi.connected=true;WiFi.current="GATEWAY";assert(connectKnownInternet());assert(WiFi.disconnects==0&&WiFi.beginCalls==0);
 reset();cacheValid=true;assert(connectKnownInternet());assert(WiFi.beginCalls==1&&WiFi.current=="GATEWAY");
 reset();cacheValid=true;WiFi.joinFails=true;WiFi.scans={{"GATEWAY",-89,1,{1,1,1,1,1,1}}};assert(!connectKnownInternet());assert(ticks<=1250&&WiFi.beginCalls==1);
 reset();WiFi.scans={{"GATEWAY",-89,1,{1,1,1,1,1,1}},{"GATEWAY",-86,11,{9,9,9,9,9,9}}};assert(connectKnownInternet());assert((WiFi.beginBssid==std::array<uint8_t,6>{9,9,9,9,9,9}));
 reset();cacheValid=true;skipWifiCacheOnce=true;WiFi.scans={{"GATEWAY",-84,1,{7,7,7,7,7,7}},{"GATEWAY",-58,11,{8,8,8,8,8,8}}};assert(connectKnownInternet());assert(!skipWifiCacheOnce&&WiFi.beginCalls==1&&cacheSaves==1&&(WiFi.beginBssid==std::array<uint8_t,6>{8,8,8,8,8,8}));
 reset();cacheValid=true;WiFi.currentRssi=-88;WiFi.scans={{"GATEWAY",-86,1,{7,7,7,7,7,7}},{"GATEWAY",-61,11,{4,4,4,4,4,4}}};assert(connectKnownInternet());assert(WiFi.beginCalls==2&&cacheSaves==1&&(WiFi.beginBssid==std::array<uint8_t,6>{4,4,4,4,4,4}));
 reset();WiFi.scanFails=true;assert(!connectKnownInternet());assert(ticks==0&&gpsCalls==0);
 reset();WiFi.async=true;WiFi.stuck=true;assert(!connectKnownInternet());assert(ticks<=4005&&gpsCalls>0&&WiFi.scanStops==1);
 reset();gateway();WiFi.async=true;assert(connectKnownInternet());assert(gpsCalls>0&&cacheSaves==1);assert((WiFi.beginBssid==std::array<uint8_t,6>{6,5,4,3,2,1}));
 reset();gateway();WiFi.wrongJoin=true;assert(!connectKnownInternet());assert(ticks>=6000&&!WiFi.connected);
 reset();assert(connectExca("EXCA01_DATA"));assert(WiFi.current=="EXCA01_DATA"&&!isInternetWifi());gateway();assert(connectKnownInternet());assert(isInternetWifi()&&!networkSwitching);
 reset();WiFi.wrongJoin=true;assert(!connectExca("EXCA01_DATA"));assert(ticks>=6000&&!WiFi.connected);
 std::cout<<"Gateway vs EXCA role, clean switch, cache/fallback, failed/stuck async scans and wrong-SSID rejection passed\n";
}
'''
FAIR=r'''
bool sdReady=true;const char *DT_LOG_FILE_BIN="own",*DT_OFFSET_FILE="ownOff",*RELAY_LOG_FILE_BIN="legacy",*RELAY_OFFSET_FILE="legacyOff";
int pending[3]={100,100,100};std::vector<int> order;
bool recoverRelayTransfer(){return true;}
bool connectMQTT(){return true;}
bool queueHasPending(const char* p,const char*){return pending[std::string(p)=="own"?0:1]>0;}
String nextRelayBatchPath(){return pending[2]>0?"batch":"";}
bool publishBinaryQueueChunk(const char* p,const char*,int records){assert(records==16);int i=std::string(p)=="own"?0:1;order.push_back(i);pending[i]-=std::min(records,pending[i]);return true;}
bool publishRelayBatchFiles(){order.push_back(2);pending[2]-=std::min(16,pending[2]);return true;}
'''
FAIR_TEST=r'''
int main(){WiFi.connected=true;WiFi.current="GATEWAY";for(int n=0;n<9;++n)assert(tryInternetAndPublishAll());for(int n=0;n<9;++n)assert(order[n]==n%3);assert(hasUploadBacklog());pending[0]=pending[1]=pending[2]=0;assert(!hasUploadBacklog());auto count=order.size();assert(tryInternetAndPublishAll());assert(order.size()==count);std::cout<<"Actual DT drain: fair own/legacy/batch turns, at most 16 records per turn, and empty queue passed\n";}
'''

def compile_run(code,label):
    with tempfile.TemporaryDirectory(prefix='gps-net-') as td:
        td=Path(td);(td/'Arduino.h').write_text(ARDUINO);(td/'test.cpp').write_text(code)
        subprocess.run(['clang++','-std=c++17','-fsanitize=address,undefined','-I',str(td),'-I',str(ROOT/'dt_binary'),str(td/'test.cpp'),'-o',str(td/'test')],check=True)
        subprocess.run([str(td/'test')],check=True,timeout=15)
        print(label)

def run():
    for name in ('network_policy.h','network_io.h','network_wifi.h','cooperative_mqtt_client.h'):
        assert (ROOT/'exca_binary'/name).read_bytes()==(ROOT/'dt_binary'/name).read_bytes()
    compile_run(BASE+IO,'Network policy/I/O tests passed')
    source=(ROOT/'dt_binary/dt_binary.ino').read_text()
    a=source.index('bool connectExca(');b=source.index('bool waitTcpLine(',a)
    compile_run(BASE+WIFI+source[a:b]+WIFI_TEST,'Actual Wi-Fi helpers and EXCA association passed')
    a=source.index('bool hasUploadBacklog() {');b=source.index('// ================= EXCA P2P HARVESTER',a)
    compile_run(BASE+WIFI+FAIR+source[a:b]+FAIR_TEST,'Fair scheduler tests passed')
    for unit,handler in [('exca','handleGPS'),('dt','handleDTGps')]:
        text=(ROOT/f'{unit}_binary/{unit}_binary.ino').read_text()
        a=text.index('void serviceMqttIo() {');b=text.index('void serviceNetworkWait()',a)
        guard=f'bool busy=false;int nested=0;void {handler}(){{if(!busy)++nested;}}\n'
        guard+=text[a:b]+'int main(){serviceMqttIo();assert(!busy&&nested==0);busy=true;serviceMqttIo();assert(busy&&nested==0);}'
        compile_run(BASE+guard,f'{unit}: actual MQTT/GPS callback reentrancy guard passed')
    native=r'''
#include "Arduino.h"
#include <cassert>
#include <sys/socket.h>
uint32_t millis(){return 0;}void delay(unsigned long){}void esp_task_wdt_reset(){}
#include "network_io.h"
int main(){int sockets[2];assert(socketpair(AF_UNIX,SOCK_STREAM,0,sockets)==0);int size=1024;assert(setsockopt(sockets[0],SOL_SOCKET,SO_SNDBUF,&size,sizeof(size))==0);uint8_t data[8192]{};bool blocked=false;for(int i=0;i<10000;++i){int n=networkSendNonblocking(sockets[0],data,sizeof(data));assert(n>=0);if(!n){blocked=true;break;}}assert(blocked);assert(networkSendNonblocking(-1,data,1)<0);}
'''
    compile_run(native,'Production socket adapter: native backpressure/EAGAIN test passed')

if __name__=='__main__':run()
