const http=require('node:http'), fs=require('node:fs'), path=require('node:path');
const {URL}=require('node:url');
const root=path.join(__dirname,'static');
const types={'.html':'text/html; charset=utf-8','.css':'text/css; charset=utf-8','.woff2':'font/woff2','.svg':'image/svg+xml','.png':'image/png','.webp':'image/webp','.jpg':'image/jpeg','.jpeg':'image/jpeg','.js':'text/javascript; charset=utf-8'};
const port=Number(process.argv[2]||4397);
if (!Number.isInteger(port)||port<1024||port>65535) throw new Error('Invalid preview port');
http.createServer((req,res)=>{
  const url=new URL(req.url,'http://localhost');
  if(url.pathname==='/__storybox_preview'){res.writeHead(200,{'Content-Type':'text/plain'});res.end('storybox-local-ui-preview');return;}
  if(url.pathname==='/admin/'){res.writeHead(308,{Location:'/admin'});res.end();return;}
  if(url.pathname.startsWith('/api/')){
    res.writeHead(url.pathname==='/api/me'&&req.method==='GET'?401:503,{'Content-Type':'application/json'});
    res.end(JSON.stringify({detail:'本地界面预览未连接数据库；设备码登录请在正式服务中验证。'}));return;
  }
  let pathname;
  try{pathname=decodeURIComponent(url.pathname);}catch{res.writeHead(400).end();return;}
  const file=path.resolve(root,pathname==='/'?'index.html':pathname==='/admin'?'admin.html':'.'+pathname);
  if(!file.startsWith(root+path.sep)||!Object.hasOwn(types,path.extname(file))){res.writeHead(404).end();return;}
  fs.readFile(file,(err,bytes)=>{
    if(err){res.writeHead(404).end();return;}
    res.writeHead(200,{'Content-Type':types[path.extname(file)],'Cache-Control':'no-store'});
    res.end(req.method==='HEAD'?undefined:bytes);
  });
}).listen(port,'127.0.0.1',()=>console.log('Story Box local UI preview: http://127.0.0.1:'+port+'/'));