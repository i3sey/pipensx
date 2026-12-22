# pipensx Feedback Worker (GitHub Issues + Telegram)

Принимает анонимные баг-репорты и фидбэк с [site/report.html](../../site/report.html) (на GitHub Pages), создаёт GitHub Issue и пересылает прикреплённые `pipensx.log` или фото QR-экрана в Telegram без сжатия.

## Что нужно подготовить

1. **Telegram-бот:**
   - Создайте бота через `@BotFather` и сохраните `TELEGRAM_BOT_TOKEN`.
   - Узнайте `TELEGRAM_CHAT_ID` (ваш личный ID или ID группы/канала, куда добавлен бот).

2. **GitHub Token:**
   - Создайте **Fine-grained Personal Access Token** на GitHub (`Settings → Developer settings → Fine-grained tokens`).
   - Выберите только ваш репозиторий `pipensx` и право **Issues: Read and write**.

3. **Cloudflare Worker:**
   - Зайдите в [Cloudflare Dashboard](https://dash.cloudflare.com/) → **Workers & Pages** → **Create** → **Create Worker** (или через CLI `npx wrangler deploy` из этой папки).
   - В `wrangler.toml` укажите `GITHUB_REPO = "<owner>/<repo>"` и `ALLOWED_ORIGIN = "https://<owner>.github.io"`.
   - В настройках Worker (**Settings → Variables and Secrets**) добавьте 3 секрета:
     - `TELEGRAM_BOT_TOKEN`
     - `TELEGRAM_CHAT_ID`
     - `GITHUB_TOKEN`

4. **Подключить форму на сайте:**
   - Скопируйте URL задеплоенного Worker (вида `https://pipensx-feedback.<subdomain>.workers.dev`).
   - Вставьте его в `WORKER_URL` в [site/js/report.js](../../site/js/report.js).
