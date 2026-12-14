const i18n = {
  en: {
    navFeatures: "Features",
    navScreenshots: "Screenshots",
    navInstall: "Installation",
    navSpecs: "Specs",
    navReport: "Report a Bug",
    heroTag: "NINTENDO SWITCH HOMEBREW",
    heroHeading: "BitTorrent client & package installer for Nintendo Switch",
    heroLead: "Download games, updates, DLC and fan ports directly on your console. Installs NSP, NSZ and XCI packages on the fly without needing twice the free storage space.",
    btnDownload: "Download pipensx.nro",
    btnStartGuide: "How to start",
    btnGitLab: "GitLab Repository",
    metaCFW: "CFW: Atmosphère",
    metaArch: "C11 / C++20",
    metaUI: "Borealis 60 FPS",
    bannerCaption: "Downloads view: Active torrent transfers and categories",
    featuresLabel: "CAPABILITIES",
    featuresTitle: "Engineered specifically for Nintendo Switch",
    featStreamTitle: "Direct Streaming Installation",
    featStreamDesc: "Streams package data directly into NAND or SD card storage while downloading. Eliminates the requirement to keep 30 GB free for the archive plus 30 GB for the installed game.",
    featDebridTitle: "Debrid & HTTP Acceleration",
    featDebridDesc: "Native support for TorBox, TorrServer, Real-Debrid, and AllDebrid. Downloads cached torrents over encrypted HTTPS connections at full line speed.",
    featTorrentTitle: "Embedded BitTorrent Engine",
    featTorrentDesc: "Complete standalone C11 BitTorrent core with libutp, mainline DHT, tracker scrape, piece integrity hashing, and optimized SD card write buffering.",
    featLibraryTitle: "Installed Titles & Port Manager",
    featLibraryDesc: "Inspect installed games, base builds, DLCs, and version numbers. Automatically detects PC game ports and deploys LayeredFS game files.",
    featBorealisTitle: "Native Controller Interface",
    featBorealisDesc: "Fluid 60 FPS interface built on Borealis. Full support for Joy-Cons, Pro Controllers, D-Pad, analog stick scrolling, and capacitive touchscreen.",
    featSecurityTitle: "Open & Audited Source",
    featSecurityDesc: "No telemetry, no hidden accounts, and zero proprietary trackers. Source code is open and scanned via GitLab Secret Detection and SAST.",
    screensLabel: "INTERFACE",
    screensTitle: "Actual Nintendo Switch captures",
    screen1Title: "Game Catalog & Navigation",
    screen1Desc: "Fast catalog grid with cover art, release details, genres, and instant search.",
    screen2Title: "Details & Versions",
    screen2Desc: "Inspect version numbers, descriptions, screenshots, and choose download sources.",
    screen3Title: "Active Downloads Queue",
    screen3Desc: "Track transfer speed, peer count, ETA, download categories, and installation progress.",
    screen4Title: "Installed Titles & Management",
    screen4Desc: "Direct sidebar actions: view updates, inspect DLC, uninstall files, and launch games.",
    navStart: "How to start",
    startCount: "Step % of 4",
    startHome: "Home",
    startNext: "Next →",
    startBack: "← Back",
    startDone: "Done",
    startOne: "What is pipensx?",
    startIntro: "With pipensx you can download games, updates and DLC right on your Nintendo Switch. You’ll need Atmosphère set up first.",
    startFile: "The pipensx.nro file is the app itself. Copying it to microSD leaves the Switch’s system memory and firmware untouched.",
    startSpace: "With streaming installation, pipensx installs the game as it downloads. You don’t need space for a second full copy on your card.",
    startShot: "The pipensx catalog on Switch",
    startTwo: "Install on Switch",
    startCable: "USB · DBI",
    startGet: "Download pipensx.nro",
    startDbi1: "Connect the Switch to your PC with a USB-C data cable. Open DBI from hbmenu.",
    startDbi2: "Select Run MTP Responder and press A. In File Explorer, open Switch → 1: External SD Card.",
    startCopy: "Inside the switch folder, create a pipensx folder and copy the downloaded file into it.",
    startDbi4: "Once the copy finishes, press X on the Switch to exit MTP mode.",
    startSd1: "If you have a card reader, power off the console and insert the microSD into the reader.",
    startSd2: "If you don’t have a reader, leave the card in the console. Connect via USB-C and choose Hekate → Tools → USB Tools → SD Card.",
    startSd4: "Eject the drive on your PC. Reinsert the card or disconnect USB, then boot Atmosphère.",
    startLaunch: "Launch through a game · Title Override",
    startHold: "Hold R while starting any installed game and selecting a profile. Release R when hbmenu appears and choose pipensx. Opening it through Album limits available memory.",
    startWifi1: "Connect to Wi-Fi. With Ultrahand and Ultra Tuner installed, press L + R + ↑ to open the overlay.",
    startWifi2: "Press right on the D-pad and select Ultra Tuner under Packages.",
    startWifi3: "Under Downloads, open Software.",
    startWifi4: "Choose Homebrews and wait for the list to load.",
    startWifi5: "Find pipensx marked Latest and press A. Wait for installation to finish.",
    startThree: "Where should I download from?",
    startChoose: "Explore the options here. You’ll set the source on your Switch.",
    startFree: "No account needed",
    startHttps: "No need for seeders",
    startCloud: "Fast HTTPS downloads",
    startOwn: "I have a PC or VPS",
    startDirect: "Free. Choose the direct swarm option. The Switch exchanges data with other torrent users, so speed depends on seeders. Works in Russia, the CIS, the US and elsewhere on networks that allow P2P.",
    startUltra: "Free HTTPS downloads straight from the server. Enable notUltraNX in settings, open the notUltraNX account page and scan the QR code to register. Sign in and refresh the catalog index.",
    startDebrid: "Around €3 a month. The service downloads torrents to its servers and caches the files. Cached downloads start immediately over HTTPS. Useful if you prefer to avoid direct P2P on the console, for example in Germany.",
    startServer: "Run TorrServer on your PC or VPS. In pipensx choose TorrServer, open source settings and enter the server address and port. Keep the server online during the download.",
    startFour: "Your first download",
    startGame1: "In the catalog, press Y to search. Select a game and press A.",
    startGame2: "Open the file picker. Select the base game, any updates and DLC you want, then choose Install.",
    startGame3: "If prompted for a download method, select your source and press A to confirm.",
    startGame4: "Open Downloads. Once your task enters the queue, you’ll see its speed and installation progress here.",
    startPorts: "Use DBI to extract fan port archives. You’ll find them in",
    startWeb: "Check progress on your phone",
    startWebText: "Connect your phone to the same network. Enable the web companion under Settings → Network and open the address shown in your phone’s browser.",
    startHelp: "Help / Support",
    specsLabel: "TECHNICAL DETAILS",
    specsTitle: "System Requirements",
    specPlatform: "Target Platform",
    specPlatformVal: "Nintendo Switch (V1, V2, Lite, OLED) running Atmosphère CFW",
    specFormat: "Executable Format",
    specFormatVal: "Homebrew NRO (.nro)",
    specMemory: "Memory Ceiling",
    specMemoryVal: "Title Override mode recommended (3.2 GB RAM available)",
    specPackages: "Supported Packages",
    specPackagesVal: "NSP, NSZ (Zstandard compression), XCI",
    specProtocols: "Network Protocols",
    specProtocolsVal: "BitTorrent, uTP, DHT, HTTPS (TorBox, TorrServer, Real-Debrid)",
    footerText: "pipensx is open-source software built for Nintendo Switch homebrew enthusiasts.",
    footerReleases: "Releases",
    footerGitLab: "GitLab",
    footerDocs: "Documentation"
  },
  ru: {
    navFeatures: "Возможности",
    navScreenshots: "Скриншоты",
    navInstall: "Установка",
    navSpecs: "Характеристики",
    navReport: "Сообщить об ошибке",
    heroTag: "NINTENDO SWITCH HOMEBREW",
    heroHeading: "BitTorrent-клиент и установщик пакетов для Nintendo Switch",
    heroLead: "Загрузка игр, обновлений, DLC и фанатских портов прямо на консоли. Потоковая установка пакетов NSP, NSZ и XCI без необходимости держать на карте памяти двойной объем свободного места.",
    btnDownload: "Скачать pipensx.nro",
    btnStartGuide: "Как начать",
    btnGitLab: "Репозиторий GitLab",
    metaCFW: "CFW: Atmosphère",
    metaArch: "C11 / C++20",
    metaUI: "Borealis 60 FPS",
    bannerCaption: "Экран загрузок: активные раздачи, фильтры и статус потоковой установки",
    featuresLabel: "ВОЗМОЖНОСТИ",
    featuresTitle: "Разработано специально для Nintendo Switch",
    featStreamTitle: "Потоковая установка без двойного места",
    featStreamDesc: "Пакет устанавливается в память NAND или на SD-карту прямо в процессе скачивания торрента. Больше не нужно иметь 30 ГБ под архив плюс 30 ГБ под установленную игру.",
    featDebridTitle: "Поддержка Debrid и ускорение HTTP",
    featDebridDesc: "Нативная интеграция с TorBox, TorrServer, Real-Debrid и AllDebrid. Скачивание кэшированных торрентов по защищенному HTTPS на максимальной скорости интернет-канала.",
    featTorrentTitle: "Встроенный BitTorrent-движок",
    featTorrentDesc: "Автономное ядро BitTorrent на C11: протокол libutp, поддержка DHT (бестрекерный поиск), опрос трекеров, проверка контрольных сумм и буферизация записи на SD.",
    featLibraryTitle: "Управление библиотекой и портами",
    featLibraryDesc: "Просмотр установленных игр, базовых версий, патчей и дополнений. Автоматическое распознавание ПК-портов и копирование файлов LayeredFS в каталог Atmosphère.",
    featBorealisTitle: "Интерфейс под геймпад и тачскрин",
    featBorealisDesc: "Плавный интерфейс 60 кадров/сек на базе Borealis. Полное управление с Joy-Con, Pro Controller, стиков, крестовины и емкостного сенсорного экрана.",
    featSecurityTitle: "Открытый и проверяемый код",
    featSecurityDesc: "Никакой телеметрии, скрытых сервисов и проприетарных трекеров. Исходный код открыт и проверяется статическим анализатором SAST и GitLab Secret Detection.",
    screensLabel: "ИНТЕРФЕЙС",
    screensTitle: "Реальные снимки экрана с Nintendo Switch",
    screen1Title: "Каталог игр и поиск",
    screen1Desc: "Удобная сетка с обложками, фильтрацией по жанрам и моментальным поиском.",
    screen2Title: "Карточка игры и выбор версий",
    screen2Desc: "Подробное описание, проверка доступных патчей, скриншоты и выбор источников загрузки.",
    screen3Title: "Очередь активных загрузок",
    screen3Desc: "Отображение скорости, количества сидов/пиров, расчет оставшегося времени и категории.",
    screen4Title: "Установленные игры и управление",
    screen4Desc: "Боковая панель действий: проверка обновлений, DLC, удаление и запуск игр.",
    navStart: "Как начать",
    startCount: "Шаг % из 4",
    startHome: "На главную",
    startNext: "Далее →",
    startBack: "← Назад",
    startDone: "Готово",
    startOne: "Что такое pipensx?",
    startIntro: "С pipensx можно скачивать игры, обновления и DLC прямо на Nintendo Switch. На консоли уже должна стоять Atmosphère.",
    startFile: "Файл pipensx.nro — это сама программа. Когда вы копируете её на microSD, системная память и прошивка Switch остаются без изменений.",
    startSpace: "При потоковой установке pipensx ставит игру по мере загрузки. Хранить на карте ещё и полный архив не нужно.",
    startShot: "Каталог pipensx на Switch",
    startTwo: "Установка на Switch",
    startCable: "Кабель · DBI",
    startGet: "Скачать pipensx.nro",
    startDbi1: "Подключите Switch к ПК кабелем USB-C с передачей данных. В меню hbmenu запустите DBI.",
    startDbi2: "Выберите Run MTP Responder и нажмите A. В проводнике ПК откройте Switch → 1: External SD Card.",
    startCopy: "В папке switch создайте папку pipensx и скопируйте туда скачанный файл.",
    startDbi4: "Дождитесь конца копирования и нажмите X на Switch, чтобы выйти из режима MTP.",
    startSd1: "Если есть картридер, выключите консоль и вставьте в него microSD.",
    startSd2: "Без картридера оставьте карту в консоли. Подключите USB-C и выберите в Hekate → Tools → USB Tools → SD Card.",
    startSd4: "Безопасно извлеките диск на ПК. Верните карту в консоль или отключите USB, затем запустите Atmosphère.",
    startLaunch: "Запуск через игру · Title Override",
    startHold: "Удерживайте R, пока запускаете любую установленную игру и выбираете профиль. Когда откроется hbmenu, отпустите R и выберите pipensx. Через Альбом приложению доступно меньше памяти.",
    startWifi1: "Подключитесь к Wi-Fi. Если Ultrahand и Ultra Tuner уже установлены, откройте оверлей сочетанием L + R + ↑.",
    startWifi2: "Нажмите вправо на крестовине и выберите Ultra Tuner на вкладке Packages.",
    startWifi3: "В разделе Downloads откройте Software.",
    startWifi4: "Выберите Homebrews и дождитесь загрузки списка.",
    startWifi5: "Найдите pipensx с пометкой Latest и нажмите A. Дождитесь конца установки.",
    startThree: "Откуда скачивать?",
    startChoose: "Выберите подходящий вариант. Сам источник вы укажете на Switch.",
    startFree: "Хочу начать без регистрации",
    startHttps: "Хочу скачать без сидов",
    startCloud: "Мне важна скорость по HTTPS",
    startOwn: "У меня есть ПК или VPS",
    startDirect: "Бесплатно. Выберите «Напрямую из раздачи». Консоль обменивается данными с другими участниками торрента. Скорость зависит от тех, кто раздаёт файлы. Подходит в РФ, СНГ, США и других странах, если ваша сеть допускает P2P.",
    startUltra: "Бесплатная загрузка с сервера по HTTPS. В настройках включите notUltraNX, откройте «Аккаунт notUltraNX» и отсканируйте QR-код для регистрации. Войдите и обновите индекс каталога.",
    startDebrid: "Около 3 € в месяц. Сервис скачивает торрент на сервер и хранит файлы в кэше. Если они уже там, загрузка по HTTPS начнётся сразу. Удобно, если хотите избежать прямого P2P на консоли, например в Германии.",
    startServer: "Запустите TorrServer на ПК или VPS. В pipensx выберите «Свой TorrServer» → «Настроить источник» и введите адрес сервера с портом. Сервер должен оставаться доступным во время загрузки.",
    startFour: "Первая загрузка",
    startGame1: "В каталоге нажмите Y для поиска. Выберите игру и нажмите A.",
    startGame2: "Откройте «Выбор файлов». Отметьте основную игру (Base), нужные обновления и DLC. Выберите установку.",
    startGame3: "Если появится вопрос «Как качать релизы», выберите источник и подтвердите кнопкой A.",
    startGame4: "Откройте «Загрузки». Когда задача появится в очереди, здесь будут видны скорость и ход установки.",
    startPorts: "Архивы фанатских портов можно распаковать через DBI. Ищите их в папке",
    startWeb: "Как следить за загрузкой с телефона",
    startWebText: "Подключите телефон к той же сети. В разделе «Настройки» → «Сеть» включите веб-компаньон и откройте указанный адрес в браузере телефона.",
    startHelp: "Помощь / Поддержка",
    specsLabel: "ТЕХНИЧЕСКИЕ ДАННЫЕ",
    specsTitle: "Системные требования",
    specPlatform: "Платформа",
    specPlatformVal: "Nintendo Switch (V1, V2, Lite, OLED) с прошивкой Atmosphère CFW",
    specFormat: "Формат файла",
    specFormatVal: "Homebrew NRO (.nro)",
    specMemory: "Выделение памяти",
    specMemoryVal: "Режим Title Override (доступно 3.2 ГБ оперативной памяти)",
    specPackages: "Поддерживаемые форматы",
    specPackagesVal: "NSP, NSZ (сжатие Zstandard), XCI",
    specProtocols: "Сетевые протоколы",
    specProtocolsVal: "BitTorrent, uTP, DHT, HTTPS (TorBox, TorrServer, Real-Debrid)",
    footerText: "pipensx — открытое программное обеспечение для энтузиастов Nintendo Switch homebrew.",
    footerReleases: "Релизы",
    footerGitLab: "GitLab",
    footerDocs: "Документация"
  }
};

let refreshStart;
let currentLang = "en";

function setLanguage(lang) {
  if (!i18n[lang]) return;
  currentLang = lang;
  localStorage.setItem("pipensx_lang", lang);
  document.documentElement.lang = lang;

  document.querySelectorAll("[data-i18n]").forEach((el) => {
    const key = el.getAttribute("data-i18n");
    if (i18n[lang][key]) {
      el.textContent = i18n[lang][key];
    }
  });

  document.querySelectorAll("[data-i18n-alt]").forEach(img => {
    img.alt = i18n[lang][img.dataset.i18nAlt];
  });
  document.querySelector(".start-guide").setAttribute("aria-label", i18n[lang].navStart);
  refreshStart?.();
  document.querySelectorAll(".lang-btn").forEach((btn) => {
    btn.classList.toggle("active", btn.getAttribute("data-lang") === lang);
  });
}

function initModal() {
  const modal = document.getElementById("img-modal");
  const modalImg = document.getElementById("modal-img");
  const closeBtn = document.getElementById("modal-close");

  function openModal(src, alt) {
    modalImg.src = src;
    modalImg.alt = alt || "Screenshot";
    modal.classList.add("active");
    document.body.style.overflow = "hidden";
  }

  function closeModal() {
    modal.classList.remove("active");
    document.body.style.overflow = "";
  }

  document.querySelectorAll(".zoomable").forEach((el) => {
    el.addEventListener("click", () => {
      const img = el.tagName === "IMG" ? el : el.querySelector("img");
      if (img) openModal(el.dataset.zoom || img.src, img.alt);
    });
  });

  closeBtn.addEventListener("click", closeModal);
  modal.addEventListener("click", (e) => {
    if (e.target === modal) closeModal();
  });

  document.addEventListener("keydown", (e) => {
    if (e.key === "Escape" && modal.classList.contains("active")) {
      closeModal();
    }
  });
}

document.addEventListener("DOMContentLoaded", () => {
  const saved = localStorage.getItem("pipensx_lang");
  const browserLang = (navigator.language || "").startsWith("ru") ? "ru" : "en";
  setLanguage(saved || browserLang);

  document.querySelectorAll(".lang-btn").forEach((btn) => {
    btn.addEventListener("click", () => {
      setLanguage(btn.getAttribute("data-lang"));
    });
  });

  // Keep old installation bookmarks pointing at the installation step.
  function redirectInstall() {
    if (location.hash === "#installation" || location.hash === "#install") {
      history.replaceState(null, "", "#start/2");
    }
  }
  redirectInstall();
  window.addEventListener("hashchange", redirectInstall);
  refreshStart = initStartGuide();
  initModal();
});
