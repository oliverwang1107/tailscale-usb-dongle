# secrets/

`tailnet.env` 放 Wi-Fi 與 Tailscale auth key，只存在本機，已被 `.gitignore` 排除。
編譯時由腳本讀入韌體；不要把內容貼到對話、文件或 commit 裡。
測試結束後到 Tailscale 後台撤銷這把 key。
