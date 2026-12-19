# Shared by the two /admin locations in the walkie-relay site. Installed to /etc/nginx/walkie-relay-admin.inc.
proxy_set_header Host $host;
proxy_set_header CF-Connecting-IP $walkie_client;
proxy_set_header Connection "";
proxy_pass http://127.0.0.1:8002;
