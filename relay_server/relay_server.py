#!/usr/bin/env python3
from http.server import HTTPServer, BaseHTTPRequestHandler
import urllib.parse
import urllib.request
import os

PORT = int(os.getenv('PORT', ''))
GAS_URL = os.getenv('GAS_URL', '')

if not GAS_URL:
    raise ValueError("環境変数GAS_URLが設定されていません")

class RelayHandler(BaseHTTPRequestHandler):
    def do_GET(self):
        parsed_path = urllib.parse.urlparse(self.path)
        query = parsed_path.query
        
        print(f"受信: {self.path}")
        
        full_url = f"{GAS_URL}?{query}"
        print(f"転送: {full_url}")
        
        try:
            response = urllib.request.urlopen(full_url, timeout=10)
            result = response.read().decode('utf-8')
            
            self.send_response(200)
            self.send_header('Content-type', 'text/plain')
            self.end_headers()
            self.wfile.write(b'OK')
            
            print(f"成功: {result}")
            
        except Exception as e:
            self.send_response(500)
            self.send_header('Content-type', 'text/plain')
            self.end_headers()
            self.wfile.write(b'ERROR')
            
            print(f"エラー: {e}")
    
    def log_message(self, format, *args):
        pass

def run(port):
    server_address = ('', port)
    httpd = HTTPServer(server_address, RelayHandler)
    print(f'HTTPサーバー起動: http://0.0.0.0:{port}')
    print('Ctrl+C で停止')
    httpd.serve_forever()

if __name__ == '__main__':
    run(PORT)