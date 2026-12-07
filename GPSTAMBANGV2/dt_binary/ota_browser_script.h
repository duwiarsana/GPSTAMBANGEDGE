#ifndef GPS_OTA_BROWSER_SCRIPT_H
#define GPS_OTA_BROWSER_SCRIPT_H
static const char OTA_BROWSER_SCRIPT[] = R"OTAJS(
<script>
(function(){
  var form=document.getElementById('otaForm');
  var fileInput=document.getElementById('firmwareFile');
  var button=document.getElementById('btnUpload');
  var status=document.getElementById('otaStatus');
  var bar=document.getElementById('bar'), txt=document.getElementById('txt');
  var save=document.querySelector("form[action='/save'] button");
  var available=%OTA_AVAILABLE%, limit=%OTA_MAX%;
  var uploading=false;
  function message(text,ok){status.textContent=text;status.style.color=ok?'#10b981':'#f87171';}
  function release(){uploading=false;button.disabled=false;button.innerText='FLASH FIRMWARE (.BIN)';if(save)save.disabled=false;}
  form.onsubmit=function(e){
    e.preventDefault();if(uploading)return;
    if(!available){message('Layanan update belum tersedia. Restart perangkat lalu coba lagi.',false);return;}
    if(!fileInput.files.length)return;
    var file=fileInput.files[0];
    if(!/\.bin$/i.test(file.name)||/\.(merged|bootloader|partitions)\.bin$/i.test(file.name)){
      message('Pilih file aplikasi .ino.bin untuk %OTA_ROLE%, bukan merged/bootloader/partitions.',false);return;
    }
    if(file.size<512||file.size>limit){message('Ukuran firmware tidak sesuai dengan ruang update perangkat.',false);return;}
    uploading=true;button.disabled=true;if(save)save.disabled=true;
    button.innerText='Sedang Upload...';document.getElementById('prg').style.display='block';
    bar.style.width='0%';txt.innerText='0%';message('Mengirim firmware %OTA_ROLE%...',true);
    var xhr=new XMLHttpRequest();
    xhr.open('POST','http://'+window.location.hostname+':81/update',true);
    xhr.setRequestHeader('Content-Type','application/octet-stream');
    xhr.timeout=240000;
    xhr.upload.onprogress=function(evt){if(evt.lengthComputable){var p=Math.round(evt.loaded/evt.total*100);bar.style.width=p+'%';txt.innerText=p==100?'Menunggu verifikasi...':'Upload: '+p+'%';}};
    xhr.onload=function(){
      var result=null;try{result=JSON.parse(xhr.responseText);}catch(ignore){}
      if(xhr.status==200&&result&&result.ok===true&&result.state==='accepted'){
        txt.innerText='Tervalidasi';
        message('Firmware tervalidasi dan diterima. Perangkat akan restart; boot baru belum dikonfirmasi.',true);
        button.innerText='Menunggu restart...';
      }else{release();message(result&&result.message?result.message:'Update gagal: respons perangkat tidak menyatakan sukses.',false);}
    };
    function uncertain(){release();message('Koneksi terputus atau batas waktu tercapai. Hasil belum dapat dipastikan; sambungkan ulang dan periksa perangkat.',false);}
    xhr.onerror=uncertain;xhr.ontimeout=uncertain;xhr.onabort=uncertain;
    xhr.send(file);
  };
})();
</script>
)OTAJS";
#endif
