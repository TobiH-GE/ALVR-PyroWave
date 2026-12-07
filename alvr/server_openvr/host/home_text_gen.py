# ALVR Home's texts in all its languages: writes home_text.h and home_text.cpp (UTF-8 with BOM, so
# MSVC reads the characters right). Edit the table here, then run: python home_text_gen.py
# Every translation of a text must have the same placeholders {0}, {1}, ... as the English one.
import os, re

LANGS = [  # code, native name, locale
    ('en', 'English', 'en-US'), ('de', 'Deutsch', 'de-DE'), ('fr', 'Français', 'fr-FR'), ('es', 'Español', 'es-ES'),
    ('it', 'Italiano', 'it-IT'), ('pt', 'Português', 'pt-BR'), ('nl', 'Nederlands', 'nl-NL'), ('pl', 'Polski', 'pl-PL'),
    ('ru', 'Русский', 'ru-RU'), ('ja', '日本語', 'ja-JP'), ('zh', '简体中文', 'zh-CN'), ('ko', '한국어', 'ko-KR'),
]

# id: en, de, fr, es, it, pt, nl, pl, ru, ja, zh, ko
T = [
# Why a game crashed (its exception code).
('Exception', ['exception', 'Ausnahme', 'exception', 'excepción', 'eccezione', 'exceção', 'uitzondering', 'wyjątek', 'исключение', '例外', '异常', '예외']),
('AccessViolation', ['access violation', 'Zugriffsverletzung', "violation d'accès", 'infracción de acceso', 'violazione di accesso', 'violação de acesso', 'toegangsschending', 'naruszenie dostępu', 'нарушение доступа', 'アクセス違反', '访问冲突', '액세스 위반']),
('FastFail', ['fail-fast abort', 'Notabbruch', "arrêt d'urgence", 'cierre de emergencia', 'arresto di emergenza', 'encerramento de emergência', 'noodstop', 'awaryjne zakończenie', 'аварийное завершение', '緊急終了', '紧急终止', '긴급 종료']),
('StackOverflow', ['stack overflow', 'Stapelüberlauf', 'dépassement de pile', 'desbordamiento de pila', 'overflow dello stack', 'estouro de pilha', 'stackoverloop', 'przepełnienie stosu', 'переполнение стека', 'スタックオーバーフロー', '栈溢出', '스택 오버플로']),
('HeapCorruption', ['heap corruption', 'Heap beschädigt', 'tas corrompu', 'montón dañado', 'heap danneggiato', 'heap corrompido', 'heap beschadigd', 'uszkodzona sterta', 'повреждение кучи', 'ヒープ破損', '堆损坏', '힙 손상']),
('OutOfMemory', ['out of memory', 'kein Speicher mehr', 'mémoire insuffisante', 'sin memoria', 'memoria esaurita', 'sem memória', 'onvoldoende geheugen', 'brak pamięci', 'недостаточно памяти', 'メモリ不足', '内存不足', '메모리 부족']),
('IllegalInstruction', ['illegal instruction', 'ungültiger Befehl', 'instruction illégale', 'instrucción no válida', 'istruzione non valida', 'instrução inválida', 'ongeldige instructie', 'nieprawidłowa instrukcja', 'недопустимая инструкция', '不正な命令', '非法指令', '잘못된 명령']),
('DivideByZero', ['division by zero', 'Division durch null', 'division par zéro', 'división por cero', 'divisione per zero', 'divisão por zero', 'deling door nul', 'dzielenie przez zero', 'деление на ноль', 'ゼロ除算', '除以零', '0으로 나누기']),
('CppException', ['unhandled C++ exception', 'unbehandelte C++-Ausnahme', 'exception C++ non gérée', 'excepción de C++ no controlada', 'eccezione C++ non gestita', 'exceção C++ não tratada', 'onafgehandelde C++-uitzondering', 'nieobsłużony wyjątek C++', 'необработанное исключение C++', '未処理の C++ 例外', '未处理的 C++ 异常', '처리되지 않은 C++ 예외']),
('Breakpoint', ['breakpoint', 'Haltepunkt', "point d'arrêt", 'punto de interrupción', 'punto di interruzione', 'ponto de interrupção', 'onderbrekingspunt', 'punkt przerwania', 'точка останова', 'ブレークポイント', '断点', '중단점']),
# Header, tooltips, status.
('ReadingGames', ['Reading the games …', 'Spiele werden gelesen …', 'Lecture des jeux …', 'Leyendo los juegos …', 'Lettura dei giochi …', 'Lendo os jogos …', 'Games worden gelezen …', 'Wczytywanie gier …', 'Чтение игр …', 'ゲームを読み込み中 …', '正在读取游戏 …', '게임을 읽는 중 …']),
('TipHome', ['Back to the games', 'Zu den Spielen', 'Retour aux jeux', 'Volver a los juegos', 'Torna ai giochi', 'Voltar aos jogos', 'Terug naar de games', 'Wróć do gier', 'К играм', 'ゲーム一覧へ', '返回游戏', '게임 목록으로']),
('TipSortName', ['Sort (now: A–Z)', 'Sortieren (jetzt: A–Z)', 'Trier (actuellement : A–Z)', 'Ordenar (ahora: A–Z)', 'Ordina (ora: A–Z)', 'Ordenar (agora: A–Z)', 'Sorteren (nu: A–Z)', 'Sortuj (teraz: A–Z)', 'Сортировка (сейчас: A–Z)', '並べ替え（現在: A–Z）', '排序（当前：A–Z）', '정렬 (현재: A–Z)']),
('TipSortRecent', ['Sort (now: last played)', 'Sortieren (jetzt: zuletzt gespielt)', 'Trier (actuellement : joués récemment)', 'Ordenar (ahora: jugados recientemente)', 'Ordina (ora: giocati di recente)', 'Ordenar (agora: jogados recentemente)', 'Sorteren (nu: laatst gespeeld)', 'Sortuj (teraz: ostatnio grane)', 'Сортировка (сейчас: недавние)', '並べ替え（現在: 最近プレイ）', '排序（当前：最近游玩）', '정렬 (현재: 최근 플레이)']),
('Settings', ['Settings', 'Einstellungen', 'Paramètres', 'Ajustes', 'Impostazioni', 'Configurações', 'Instellingen', 'Ustawienia', 'Настройки', '設定', '设置', '설정']),
('TipQuit', ['Quit ALVR (at once)', 'ALVR beenden (sofort)', 'Quitter ALVR (immédiatement)', 'Salir de ALVR (al instante)', 'Esci da ALVR (subito)', 'Sair do ALVR (imediatamente)', 'ALVR afsluiten (direct)', 'Zamknij ALVR (od razu)', 'Выйти из ALVR (сразу)', 'ALVR を終了（すぐに）', '退出 ALVR（立即）', 'ALVR 종료 (즉시)']),
('TipCloseWindow', ['Close window', 'Fenster schließen', 'Fermer la fenêtre', 'Cerrar ventana', 'Chiudi finestra', 'Fechar janela', 'Venster sluiten', 'Zamknij okno', 'Закрыть окно', 'ウィンドウを閉じる', '关闭窗口', '창 닫기']),
('TipMonitor', ['Show monitor {0}', 'Monitor {0} anzeigen', "Afficher l'écran {0}", 'Mostrar monitor {0}', 'Mostra monitor {0}', 'Mostrar monitor {0}', 'Monitor {0} tonen', 'Pokaż monitor {0}', 'Показать монитор {0}', 'モニター {0} を表示', '显示显示器 {0}', '모니터 {0} 표시']),
('MaxWindows', ['At most {0} windows', 'Höchstens {0} Fenster', '{0} fenêtres au maximum', 'Como máximo {0} ventanas', 'Al massimo {0} finestre', 'No máximo {0} janelas', 'Maximaal {0} vensters', 'Maksymalnie {0} okna', 'Не более {0} окон', 'ウィンドウは最大 {0} 個', '最多 {0} 个窗口', '창은 최대 {0}개']),
# Monitors.
('MonitorFetching', ['Getting monitor {0} …', 'Monitor {0} wird geholt …', "Récupération de l'écran {0} …", 'Obteniendo el monitor {0} …', 'Acquisizione del monitor {0} …', 'Obtendo o monitor {0} …', 'Monitor {0} wordt opgehaald …', 'Pobieranie monitora {0} …', 'Получение монитора {0} …', 'モニター {0} を取得中 …', '正在获取显示器 {0} …', '모니터 {0} 가져오는 중 …']),
('MonitorNotOnGpu', ["Monitor {0} is not connected to the host's GPU", 'Monitor {0} ist nicht an der GPU des Hosts angeschlossen', "L'écran {0} n'est pas branché sur le GPU de l'hôte", 'El monitor {0} no está conectado a la GPU del host', "Il monitor {0} non è collegato alla GPU dell'host", 'O monitor {0} não está conectado à GPU do host', 'Monitor {0} is niet aangesloten op de GPU van de host', 'Monitor {0} nie jest podłączony do GPU hosta', 'Монитор {0} не подключён к GPU хоста', 'モニター {0} はホストの GPU に接続されていません', '显示器 {0} 未连接到主机的 GPU', '모니터 {0}이(가) 호스트 GPU에 연결되어 있지 않습니다']),
('MonitorDenied', ['Windows does not allow the monitor right now (lock screen or UAC prompt?)', 'Windows lässt den Monitor gerade nicht zu (Sperrbildschirm oder UAC-Abfrage?)', "Windows refuse l'écran pour le moment (écran de verrouillage ou invite UAC ?)", 'Windows no permite el monitor ahora (¿pantalla de bloqueo o aviso de UAC?)', 'Windows al momento non consente il monitor (schermata di blocco o richiesta UAC?)', 'O Windows não permite o monitor agora (tela de bloqueio ou aviso do UAC?)', 'Windows staat de monitor nu niet toe (vergrendelscherm of UAC-vraag?)', 'Windows nie udostępnia teraz monitora (ekran blokady lub monit UAC?)', 'Windows сейчас не даёт доступ к монитору (экран блокировки или запрос UAC?)', 'Windows が今モニターを許可していません（ロック画面または UAC の確認?）', 'Windows 当前不允许访问显示器（锁屏或 UAC 提示？）', 'Windows가 지금 모니터를 허용하지 않습니다 (잠금 화면 또는 UAC 확인?)']),
('MonitorCannotCapture', ['Monitor {0} cannot be captured', 'Monitor {0} lässt sich nicht aufnehmen', "Impossible de capturer l'écran {0}", 'No se puede capturar el monitor {0}', 'Impossibile catturare il monitor {0}', 'Não é possível capturar o monitor {0}', 'Monitor {0} kan niet worden opgenomen', 'Nie można przechwycić monitora {0}', 'Не удаётся захватить монитор {0}', 'モニター {0} をキャプチャできません', '无法捕获显示器 {0}', '모니터 {0}을(를) 캡처할 수 없습니다']),
('MonitorNoMemory', ["No memory for the monitor's picture", 'Kein Speicher für das Bild des Monitors', "Mémoire insuffisante pour l'image de l'écran", 'Sin memoria para la imagen del monitor', "Memoria insufficiente per l'immagine del monitor", 'Sem memória para a imagem do monitor', 'Geen geheugen voor het beeld van de monitor', 'Brak pamięci na obraz monitora', 'Недостаточно памяти для изображения монитора', 'モニター画像用のメモリがありません', '没有足够内存存放显示器画面', '모니터 화면을 위한 메모리가 없습니다']),
# Tiles.
('StartingSeconds', ['starting … {0} s', 'startet … {0} s', 'démarrage … {0} s', 'iniciando … {0} s', 'avvio … {0} s', 'iniciando … {0} s', 'wordt gestart … {0} s', 'uruchamianie … {0} s', 'запуск … {0} с', '起動中 … {0} 秒', '正在启动 … {0} 秒', '시작 중 … {0}초']),
# A game's page.
('Never', ['never', 'noch nie', 'jamais', 'nunca', 'mai', 'nunca', 'nooit', 'nigdy', 'никогда', 'なし', '从未', '없음']),
('ProgramMissing', ['Program missing (no longer installed?)', 'Programm fehlt (nicht mehr installiert?)', 'Programme introuvable (désinstallé ?)', 'Falta el programa (¿ya no está instalado?)', 'Programma mancante (non più installato?)', 'Programa ausente (não está mais instalado?)', 'Programma ontbreekt (niet meer geïnstalleerd?)', 'Brak programu (odinstalowany?)', 'Программа не найдена (удалена?)', 'プログラムがありません（アンインストール済み?）', '程序缺失（已卸载？）', '프로그램 없음 (제거됨?)']),
('StartsOpenXr', ["OpenXR · directly on ALVR's runtime", 'OpenXR · direkt auf ALVRs Runtime', "OpenXR · directement sur le runtime d'ALVR", 'OpenXR · directamente en el runtime de ALVR', 'OpenXR · direttamente sul runtime di ALVR', 'OpenXR · diretamente no runtime do ALVR', 'OpenXR · direct op de runtime van ALVR', 'OpenXR · bezpośrednio w środowisku ALVR', 'OpenXR · напрямую через среду ALVR', 'OpenXR · ALVR のランタイムで直接', 'OpenXR · 直接使用 ALVR 运行时', 'OpenXR · ALVR 런타임에서 직접']),
('StartsOpenComposite', ['OpenVR · through OpenComposite ({0})', 'OpenVR · über OpenComposite ({0})', 'OpenVR · via OpenComposite ({0})', 'OpenVR · mediante OpenComposite ({0})', 'OpenVR · tramite OpenComposite ({0})', 'OpenVR · via OpenComposite ({0})', 'OpenVR · via OpenComposite ({0})', 'OpenVR · przez OpenComposite ({0})', 'OpenVR · через OpenComposite ({0})', 'OpenVR · OpenComposite 経由 ({0})', 'OpenVR · 通过 OpenComposite（{0}）', 'OpenVR · OpenComposite 사용 ({0})']),
('StartsNoOpenComposite', ['OpenVR ({0}) · OpenComposite missing, will not start', 'OpenVR ({0}) · OpenComposite fehlt, startet nicht', 'OpenVR ({0}) · OpenComposite manquant, ne démarre pas', 'OpenVR ({0}) · falta OpenComposite, no se inicia', 'OpenVR ({0}) · OpenComposite mancante, non si avvia', 'OpenVR ({0}) · OpenComposite ausente, não inicia', 'OpenVR ({0}) · OpenComposite ontbreekt, start niet', 'OpenVR ({0}) · brak OpenComposite, nie uruchomi się', 'OpenVR ({0}) · нет OpenComposite, не запустится', 'OpenVR ({0}) · OpenComposite がないため起動しません', 'OpenVR（{0}）· 缺少 OpenComposite，无法启动', 'OpenVR ({0}) · OpenComposite 없음, 시작되지 않음']),
('StartsNothing', ['neither OpenXR nor OpenVR found, will not start', 'weder OpenXR noch OpenVR gefunden, startet nicht', 'ni OpenXR ni OpenVR trouvé, ne démarre pas', 'no se encontró OpenXR ni OpenVR, no se inicia', 'né OpenXR né OpenVR trovati, non si avvia', 'nem OpenXR nem OpenVR encontrados, não inicia', 'geen OpenXR of OpenVR gevonden, start niet', 'nie znaleziono OpenXR ani OpenVR, nie uruchomi się', 'не найдены ни OpenXR, ни OpenVR, не запустится', 'OpenXR も OpenVR も見つからないため起動しません', '未找到 OpenXR 或 OpenVR，无法启动', 'OpenXR와 OpenVR를 찾을 수 없어 시작되지 않음']),
('Bits64', ['64-bit', '64 Bit', '64 bits', '64 bits', '64 bit', '64 bits', '64-bit', '64-bit', '64 бит', '64 ビット', '64 位', '64비트']),
('Bits32', ['32-bit', '32 Bit', '32 bits', '32 bits', '32 bit', '32 bits', '32-bit', '32-bit', '32 бит', '32 ビット', '32 位', '32비트']),
('RowStartsVia', ['Starts via', 'Startet über', 'Démarre via', 'Se inicia con', 'Si avvia con', 'Inicia via', 'Start via', 'Uruchamia przez', 'Запуск через', '起動方法', '启动方式', '시작 방식']),
('RowFolder', ['Folder', 'Ordner', 'Dossier', 'Carpeta', 'Cartella', 'Pasta', 'Map', 'Folder', 'Папка', 'フォルダー', '文件夹', '폴더']),
('RowProgram', ['Program', 'Programm', 'Programme', 'Programa', 'Programma', 'Programa', 'Programma', 'Program', 'Программа', 'プログラム', '程序', '프로그램']),
('RowArguments', ['Launch options', 'Startparameter', 'Options de lancement', 'Opciones de inicio', 'Opzioni di avvio', 'Opções de inicialização', 'Startopties', 'Opcje uruchamiania', 'Параметры запуска', '起動オプション', '启动选项', '실행 옵션']),
('None', ['none', 'keine', 'aucune', 'ninguna', 'nessuna', 'nenhuma', 'geen', 'brak', 'нет', 'なし', '无', '없음']),
('RowWorkingDir', ['Working folder', 'Arbeitsordner', 'Dossier de travail', 'Carpeta de trabajo', 'Cartella di lavoro', 'Pasta de trabalho', 'Werkmap', 'Folder roboczy', 'Рабочая папка', '作業フォルダー', '工作文件夹', '작업 폴더']),
('RowOpenVrDlls', ['OpenVR DLLs in', 'OpenVR-DLLs in', 'DLL OpenVR dans', 'DLL de OpenVR en', 'DLL OpenVR in', 'DLLs do OpenVR em', "OpenVR-DLL's in", 'Biblioteki OpenVR w', 'DLL OpenVR в', 'OpenVR DLL の場所', 'OpenVR DLL 位置', 'OpenVR DLL 위치']),
('RowOpenVrDll', ['OpenVR DLL in', 'OpenVR-DLL in', 'DLL OpenVR dans', 'DLL de OpenVR en', 'DLL OpenVR in', 'DLL do OpenVR em', 'OpenVR-DLL in', 'Biblioteka OpenVR w', 'DLL OpenVR в', 'OpenVR DLL の場所', 'OpenVR DLL 位置', 'OpenVR DLL 위치']),
('RowSource', ['Source', 'Quelle', 'Source', 'Origen', 'Origine', 'Origem', 'Bron', 'Źródło', 'Источник', '入手元', '来源', '출처']),
('SourceManual', ['Manual', 'Manuell', 'Manuel', 'Manual', 'Manuale', 'Manual', 'Handmatig', 'Ręcznie', 'Вручную', '手動', '手动', '수동']),
('SourceManualLong', ['Manual (added in the dashboard)', 'Manuell (im Dashboard hinzugefügt)', 'Manuel (ajouté dans le tableau de bord)', 'Manual (añadido en el panel)', 'Manuale (aggiunto nella dashboard)', 'Manual (adicionado no painel)', 'Handmatig (toegevoegd in het dashboard)', 'Ręcznie (dodano w panelu)', 'Вручную (добавлено в панели)', '手動（ダッシュボードで追加）', '手动（在仪表板中添加）', '수동 (대시보드에서 추가)']),
('FieldName', ['Name', 'Name', 'Nom', 'Nombre', 'Nome', 'Nome', 'Naam', 'Nazwa', 'Название', '名前', '名称', '이름']),
('FieldCover', ['Cover', 'Cover', 'Jaquette', 'Portada', 'Copertina', 'Capa', 'Cover', 'Okładka', 'Обложка', 'カバー', '封面', '커버']),
('RowSetByYou', ['Set by you', 'Von dir gesetzt', 'Défini par vous', 'Definido por ti', 'Impostato da te', 'Definido por você', 'Door jou ingesteld', 'Ustawione przez ciebie', 'Задано вами', 'ユーザー設定', '由你设置', '직접 설정']),
('RowLastPlayed', ['Last played', 'Zuletzt gespielt', 'Dernière partie', 'Jugado por última vez', 'Ultima partita', 'Jogado pela última vez', 'Laatst gespeeld', 'Ostatnio grane', 'Последний запуск', '最終プレイ', '上次游玩', '마지막 플레이']),
('OwnResolution', ['Own resolution for this game', 'Eigene Auflösung für dieses Spiel', 'Résolution propre à ce jeu', 'Resolución propia para este juego', 'Risoluzione propria per questo gioco', 'Resolução própria para este jogo', 'Eigen resolutie voor deze game', 'Własna rozdzielczość dla tej gry', 'Своё разрешение для этой игры', 'このゲーム専用の解像度', '此游戏的专用分辨率', '이 게임 전용 해상도']),
('PixelsSuffix', [' (pixels)', ' (Pixel)', ' (pixels)', ' (píxeles)', ' (pixel)', ' (pixels)', ' (pixels)', ' (piksele)', ' (пиксели)', '（ピクセル）', '（像素）', ' (픽셀)']),
('PerEye', ['{0} per eye', '{0} pro Auge', '{0} par œil', '{0} por ojo', '{0} per occhio', '{0} por olho', '{0} per oog', '{0} na oko', '{0} на глаз', '片目 {0}', '每只眼 {0}', '한쪽 눈 {0}']),
('HintUnknownHeadset', ["The headset's own resolution is not known yet: connect the headset once", 'Die eigene Auflösung des Headsets ist noch unbekannt: einmal mit dem Headset verbinden', 'La résolution native du casque est encore inconnue : connectez le casque une fois', 'La resolución nativa del visor aún no se conoce: conecta el visor una vez', 'La risoluzione nativa del visore non è ancora nota: collega il visore una volta', 'A resolução nativa do headset ainda é desconhecida: conecte o headset uma vez', 'De eigen resolutie van de headset is nog onbekend: verbind de headset één keer', 'Natywna rozdzielczość gogli nie jest jeszcze znana: połącz gogle raz', 'Собственное разрешение гарнитуры пока неизвестно: подключите гарнитуру один раз', 'ヘッドセット本来の解像度がまだ不明です: 一度ヘッドセットを接続してください', '尚不知道头显的原生分辨率：请连接一次头显', '헤드셋 기본 해상도를 아직 모릅니다: 헤드셋을 한 번 연결하세요']),
('HintPercent', ["Percent of the headset's resolution per side · mark: Video ({0}) · {1} · from the next start", 'Prozent der Headset-Auflösung je Seite · Strich: Video ({0}) · {1} · ab dem nächsten Start', 'Pourcentage de la résolution du casque par côté · repère : Video ({0}) · {1} · au prochain lancement', 'Porcentaje de la resolución del visor por lado · marca: Video ({0}) · {1} · desde el próximo inicio', 'Percentuale della risoluzione del visore per lato · tacca: Video ({0}) · {1} · dal prossimo avvio', 'Porcentagem da resolução do headset por lado · marca: Video ({0}) · {1} · a partir do próximo início', 'Procent van de headsetresolutie per zijde · streep: Video ({0}) · {1} · vanaf de volgende start', 'Procent rozdzielczości gogli na bok · znacznik: Video ({0}) · {1} · od następnego uruchomienia', 'Процент от разрешения гарнитуры по стороне · метка: Video ({0}) · {1} · со следующего запуска', 'ヘッドセット解像度に対する辺ごとの割合 · 目盛: Video ({0}) · {1} · 次回起動から', '占头显分辨率的百分比（每边）· 刻度：Video（{0}）· {1} · 下次启动起生效', '헤드셋 해상도 대비 변당 비율 · 표시: Video ({0}) · {1} · 다음 시작부터']),
('HintNewProfile', ['creates a game profile', 'legt ein Spielprofil an', 'crée un profil de jeu', 'crea un perfil de juego', 'crea un profilo di gioco', 'cria um perfil de jogo', 'maakt een gameprofiel aan', 'tworzy profil gry', 'создаёт профиль игры', 'ゲームプロファイルを作成', '创建游戏配置文件', '게임 프로필 생성']),
('HintProfile', ['profile “{0}”', 'Profil „{0}“', 'profil « {0} »', 'perfil «{0}»', 'profilo «{0}»', 'perfil “{0}”', 'profiel ‘{0}’', 'profil „{0}”', 'профиль «{0}»', 'プロファイル「{0}」', '配置文件“{0}”', '프로필 “{0}”']),
('HintUpscaling', [' · with upscaling {0}: {1}', ' · mit Upscaling {0}: {1}', ' · avec upscaling {0} : {1}', ' · con escalado {0}: {1}', ' · con upscaling {0}: {1}', ' · com upscaling {0}: {1}', ' · met upscaling {0}: {1}', ' · z upscalingiem {0}: {1}', ' · с апскейлингом {0}: {1}', ' · アップスケーリング {0}: {1}', ' · 启用放大 {0}：{1}', ' · 업스케일링 {0}: {1}']),
('StartGame', ['Start game', 'Spiel starten', 'Lancer le jeu', 'Iniciar juego', 'Avvia gioco', 'Iniciar jogo', 'Game starten', 'Uruchom grę', 'Запустить игру', 'ゲームを開始', '启动游戏', '게임 시작']),
('Remove', ['Remove', 'Entfernen', 'Retirer', 'Quitar', 'Rimuovi', 'Remover', 'Verwijderen', 'Usuń', 'Удалить', '削除', '移除', '제거']),
('RemoveReally', ['Really remove?', 'Wirklich entfernen?', 'Vraiment retirer ?', '¿Quitar de verdad?', 'Rimuovere davvero?', 'Remover mesmo?', 'Echt verwijderen?', 'Na pewno usunąć?', 'Точно удалить?', '本当に削除?', '确定移除？', '정말 제거할까요?']),
# The settings page.
('BaseResolution', ['Base resolution', 'Grundauflösung', 'Résolution de base', 'Resolución base', 'Risoluzione di base', 'Resolução base', 'Basisresolutie', 'Rozdzielczość bazowa', 'Базовое разрешение', '基本解像度', '基础分辨率', '기본 해상도']),
('OwnResolutions', ['Own resolutions', 'Eigene Auflösungen', 'Résolutions propres', 'Resoluciones propias', 'Risoluzioni proprie', 'Resoluções próprias', 'Eigen resoluties', 'Własne rozdzielczości', 'Свои разрешения', '個別の解像度', '专用分辨率', '개별 해상도']),
('OwnResolutionsNone', ["none (on a game's page: ⋯ on its tile)", 'keine (auf der Seite eines Spiels: ⋯ auf der Kachel)', "aucune (sur la page d'un jeu : ⋯ sur sa vignette)", 'ninguna (en la página de un juego: ⋯ en su ficha)', 'nessuna (nella pagina di un gioco: ⋯ sulla sua scheda)', 'nenhuma (na página de um jogo: ⋯ no seu bloco)', 'geen (op de pagina van een game: ⋯ op de tegel)', 'brak (na stronie gry: ⋯ na kafelku)', 'нет (на странице игры: ⋯ на плитке)', 'なし（ゲームのページ: タイルの ⋯）', '无（在游戏页面：磁贴上的 ⋯）', '없음 (게임 페이지: 타일의 ⋯)']),
('RowLanguage', ['Language', 'Sprache', 'Langue', 'Idioma', 'Lingua', 'Idioma', 'Taal', 'Język', 'Язык', '言語', '语言', '언어']),
# The test picture (the gear's page): logo and text on black, for checking the frame interpolation.
('TestPicture', ['Test picture', 'Testbild', 'Image de test', 'Imagen de prueba', 'Immagine di prova', 'Imagem de teste', 'Testbeeld', 'Obraz testowy', 'Тестовое изображение', 'テスト画像', '测试图像', '테스트 화면']),
('TestPictureBack', ['Trigger: back to ALVR Home', 'Trigger: zurück zu ALVR Home', 'Gâchette : retour à ALVR Home', 'Gatillo: volver a ALVR Home', 'Grilletto: torna ad ALVR Home', 'Gatilho: voltar ao ALVR Home', 'Trekker: terug naar ALVR Home', 'Spust: powrót do ALVR Home', 'Курок: назад в ALVR Home', 'トリガー: ALVR Home に戻る', '扳机：返回 ALVR Home', '트리거: ALVR Home으로 돌아가기']),
('SearchGamesIn', ['Search for games in', 'Spiele suchen in', 'Chercher des jeux dans', 'Buscar juegos en', 'Cerca giochi in', 'Procurar jogos em', 'Games zoeken in', 'Szukaj gier w', 'Искать игры в', 'ゲームを検索', '搜索游戏于', '게임 검색']),
('SearchProgress', ['{0} · {1} · {2} found', '{0} · {1} · {2} gefunden', '{0} · {1} · {2} trouvés', '{0} · {1} · {2} encontrados', '{0} · {1} · {2} trovati', '{0} · {1} · {2} encontrados', '{0} · {1} · {2} gevonden', '{0} · {1} · znaleziono {2}', '{0} · {1} · найдено {2}', '{0} · {1} · {2} 件', '{0} · {1} · 找到 {2} 个', '{0} · {1} · {2}개 찾음']),
('SearchResult', ['{0}: {1} new · {2} already there', '{0}: {1} neu · {2} schon da', '{0} : {1} nouveaux · {2} déjà présents', '{0}: {1} nuevos · {2} ya estaban', '{0}: {1} nuovi · {2} già presenti', '{0}: {1} novos · {2} já existentes', '{0}: {1} nieuw · {2} al aanwezig', '{0}: {1} nowych · {2} już było', '{0}: новых {1} · уже есть {2}', '{0}: 新規 {1} · 既存 {2}', '{0}：新增 {1} · 已有 {2}', '{0}: 새로 {1} · 기존 {2}']),
('SearchSkipped', [' · {0} removed ones skipped', ' · {0} entfernte übersprungen', ' · {0} retirés ignorés', ' · {0} quitados omitidos', ' · {0} rimossi ignorati', ' · {0} removidos ignorados', ' · {0} verwijderde overgeslagen', ' · {0} usuniętych pominięto', ' · пропущено удалённых: {0}', ' · 削除済み {0} 件をスキップ', ' · 跳过已移除的 {0} 个', ' · 제거된 {0}개 건너뜀']),
('RestoreRemoved', ['Bring back removed ({0})', 'Entfernte zurückholen ({0})', 'Restaurer les retirés ({0})', 'Recuperar quitados ({0})', 'Ripristina rimossi ({0})', 'Restaurar removidos ({0})', 'Verwijderde terughalen ({0})', 'Przywróć usunięte ({0})', 'Вернуть удалённые ({0})', '削除済みを戻す ({0})', '恢复已移除（{0}）', '제거한 항목 복원 ({0})']),
('RowGames', ['Games', 'Spiele', 'Jeux', 'Juegos', 'Giochi', 'Jogos', 'Games', 'Gry', 'Игры', 'ゲーム', '游戏', '게임']),
('GamesInDatabase', ['{0} in the database', '{0} in der Datenbank', '{0} dans la base de données', '{0} en la base de datos', '{0} nel database', '{0} no banco de dados', '{0} in de database', '{0} w bazie danych', '{0} в базе данных', 'データベースに {0} 件', '数据库中有 {0} 个', '데이터베이스에 {0}개']),
('NotInstalled', [' · {0} not installed', ' · {0} nicht installiert', ' · {0} non installés', ' · {0} no instalados', ' · {0} non installati', ' · {0} não instalados', ' · {0} niet geïnstalleerd', ' · {0} niezainstalowanych', ' · не установлено: {0}', ' · 未インストール {0} 件', ' · {0} 个未安装', ' · 미설치 {0}개']),
('RowRuntime', ['OpenXR runtime', 'OpenXR-Runtime', 'Runtime OpenXR', 'Runtime de OpenXR', 'Runtime OpenXR', 'Runtime OpenXR', 'OpenXR-runtime', 'Środowisko OpenXR', 'Среда OpenXR', 'OpenXR ランタイム', 'OpenXR 运行时', 'OpenXR 런타임']),
('Present', ['present', 'vorhanden', 'présent', 'presente', 'presente', 'presente', 'aanwezig', 'jest', 'есть', 'あり', '有', '있음']),
('Missing', ['missing', 'fehlt', 'manquant', 'falta', 'mancante', 'ausente', 'ontbreekt', 'brak', 'нет', 'なし', '缺失', '없음']),
('RowDatabase', ['Database', 'Datenbank', 'Base de données', 'Base de datos', 'Database', 'Banco de dados', 'Database', 'Baza danych', 'База данных', 'データベース', '数据库', '데이터베이스']),
('RowProfiles', ['Game profiles', 'Spielprofile', 'Profils de jeu', 'Perfiles de juego', 'Profili di gioco', 'Perfis de jogo', 'Gameprofielen', 'Profile gier', 'Профили игр', 'ゲームプロファイル', '游戏配置文件', '게임 프로필']),
('RowControls', ['Controls', 'Bedienung', 'Commandes', 'Controles', 'Comandi', 'Controles', 'Bediening', 'Sterowanie', 'Управление', '操作', '操作', '조작']),
('Controls', ['Trigger selects · stick left/right turns the page · stick click brings the wall closer', 'Trigger wählt · Stick links/rechts blättert · Stick-Klick holt die Wand heran', 'Gâchette : sélectionner · stick gauche/droite : changer de page · clic du stick : rapprocher le mur', 'Gatillo: seleccionar · stick izquierda/derecha: pasar página · clic del stick: acercar el muro', 'Grilletto: seleziona · stick sinistra/destra: cambia pagina · clic dello stick: avvicina la parete', 'Gatilho: seleciona · analógico esquerda/direita: muda a página · clique do analógico: aproxima a parede', 'Trigger: kiezen · stick links/rechts: bladeren · stickklik: wand dichterbij halen', 'Spust: wybór · drążek w lewo/prawo: zmiana strony · kliknięcie drążka: przybliża ścianę', 'Курок: выбор · стик влево/вправо: листать · нажатие стика: приблизить стену', 'トリガー: 選択 · スティック左右: ページ切替 · スティック押し込み: ウォールを近づける', '扳机：选择 · 摇杆左/右：翻页 · 按下摇杆：拉近墙面', '트리거: 선택 · 스틱 좌/우: 페이지 넘기기 · 스틱 클릭: 벽 가까이']),
# Starts and failures.
('GameAlreadyStarting', ['A game is already starting …', 'Ein Spiel startet schon …', 'Un jeu est déjà en cours de lancement …', 'Ya se está iniciando un juego …', 'Un gioco si sta già avviando …', 'Um jogo já está iniciando …', 'Er wordt al een game gestart …', 'Gra już się uruchamia …', 'Игра уже запускается …', '別のゲームを起動中です …', '已有游戏正在启动 …', '이미 게임을 시작하는 중입니다 …']),
('CannotStartBecause', ['{0} cannot start: {1}', '{0} lässt sich nicht starten: {1}', '{0} ne peut pas démarrer : {1}', '{0} no se puede iniciar: {1}', '{0} non può avviarsi: {1}', '{0} não pode iniciar: {1}', '{0} kan niet starten: {1}', '{0}: nie można uruchomić: {1}', '{0}: запуск невозможен: {1}', '{0} を起動できません: {1}', '{0} 无法启动：{1}', '{0}을(를) 시작할 수 없습니다: {1}']),
('StartingSteam', ['Starting Steam …', 'Steam wird gestartet …', 'Lancement de Steam …', 'Iniciando Steam …', 'Avvio di Steam …', 'Iniciando o Steam …', 'Steam wordt gestart …', 'Uruchamianie Steam …', 'Запуск Steam …', 'Steam を起動中 …', '正在启动 Steam …', 'Steam 시작 중 …']),
('SteamCannotStart', ['Steam is not running and could not be started · {0} needs Steam', 'Steam läuft nicht und ließ sich nicht starten · {0} braucht Steam', "Steam n'est pas lancé et n'a pas pu démarrer · {0} a besoin de Steam", 'Steam no se está ejecutando y no se pudo iniciar · {0} necesita Steam', 'Steam non è in esecuzione e non è stato possibile avviarlo · {0} richiede Steam', 'O Steam não está em execução e não pôde ser iniciado · {0} precisa do Steam', 'Steam draait niet en kon niet worden gestart · {0} heeft Steam nodig', 'Steam nie działa i nie dało się go uruchomić · {0} wymaga Steam', 'Steam не запущен и не удалось его запустить · {0} требуется Steam', 'Steam が起動しておらず起動もできませんでした · {0} には Steam が必要です', 'Steam 未运行且无法启动 · {0} 需要 Steam', 'Steam이 실행 중이 아니며 시작할 수 없습니다 · {0}에는 Steam이 필요합니다']),
('OpenCompositeFailed', ['{0}: OpenComposite could not be put in place (is the game still running?)', '{0}: OpenComposite ließ sich nicht einsetzen (läuft das Spiel noch?)', '{0} : impossible de mettre OpenComposite en place (le jeu tourne-t-il encore ?)', '{0}: no se pudo colocar OpenComposite (¿el juego sigue abierto?)', '{0}: impossibile inserire OpenComposite (il gioco è ancora in esecuzione?)', '{0}: não foi possível colocar o OpenComposite (o jogo ainda está em execução?)', '{0}: OpenComposite kon niet worden geplaatst (draait de game nog?)', '{0}: nie udało się wstawić OpenComposite (czy gra nadal działa?)', '{0}: не удалось подставить OpenComposite (игра ещё запущена?)', '{0}: OpenComposite を配置できませんでした（ゲームがまだ実行中?）', '{0}：无法放入 OpenComposite（游戏仍在运行？）', '{0}: OpenComposite를 넣을 수 없습니다 (게임이 아직 실행 중인가요?)']),
('GameStarting', ['{0} is starting …', '{0} startet …', '{0} démarre …', '{0} se está iniciando …', '{0} si sta avviando …', '{0} está iniciando …', '{0} wordt gestart …', '{0}: uruchamianie …', '{0}: запуск …', '{0} を起動中 …', '{0} 正在启动 …', '{0} 시작 중 …']),
('GameStartFailed', ['{0} could not be started ({1})', '{0} ließ sich nicht starten ({1})', "{0} n'a pas pu démarrer ({1})", 'No se pudo iniciar {0} ({1})', 'Impossibile avviare {0} ({1})', 'Não foi possível iniciar {0} ({1})', '{0} kon niet worden gestart ({1})', 'Nie udało się uruchomić {0} ({1})', 'Не удалось запустить {0} ({1})', '{0} を起動できませんでした ({1})', '无法启动 {0}（{1}）', '{0}을(를) 시작하지 못했습니다 ({1})']),
('SteamNotReady', ['Steam is not ready after 90 s (signed in?) · game not started', 'Steam ist nach 90 s nicht bereit (angemeldet?) · Spiel nicht gestartet', "Steam n'est pas prêt après 90 s (connecté ?) · jeu non lancé", 'Steam no está listo tras 90 s (¿sesión iniciada?) · juego no iniciado', 'Steam non è pronto dopo 90 s (accesso effettuato?) · gioco non avviato', 'O Steam não está pronto após 90 s (conectado?) · jogo não iniciado', 'Steam is na 90 s niet klaar (aangemeld?) · game niet gestart', 'Steam nie jest gotowy po 90 s (zalogowano?) · gra nie została uruchomiona', 'Steam не готов через 90 с (выполнен вход?) · игра не запущена', '90 秒経っても Steam の準備ができません（サインイン済み?） · ゲームは起動していません', '90 秒后 Steam 仍未就绪（已登录？）· 游戏未启动', '90초가 지나도 Steam이 준비되지 않았습니다 (로그인했나요?) · 게임이 시작되지 않음']),
('Crashed', ['{0} crashed after {1} s ({2})', '{0} ist nach {1} s abgestürzt ({2})', '{0} a planté après {1} s ({2})', '{0} se cerró inesperadamente tras {1} s ({2})', '{0} si è bloccato dopo {1} s ({2})', '{0} travou após {1} s ({2})', '{0} is na {1} s gecrasht ({2})', '{0}: awaria po {1} s ({2})', '{0}: сбой через {1} с ({2})', '{0} は {1} 秒後にクラッシュしました ({2})', '{0} 在 {1} 秒后崩溃（{2}）', '{0}이(가) {1}초 후 충돌했습니다 ({2})']),
('QuitAfter', ['{0} quit after {1} s (code {2})', '{0} hat sich nach {1} s beendet (Code {2})', "{0} s'est fermé après {1} s (code {2})", '{0} se cerró tras {1} s (código {2})', '{0} si è chiuso dopo {1} s (codice {2})', '{0} fechou após {1} s (código {2})', '{0} is na {1} s afgesloten (code {2})', '{0}: zakończono po {1} s (kod {2})', '{0}: завершение через {1} с (код {2})', '{0} は {1} 秒後に終了しました（コード {2}）', '{0} 在 {1} 秒后退出（代码 {2}）', '{0}이(가) {1}초 후 종료되었습니다 (코드 {2})']),
('TheGame', ['The game', 'Das Spiel', 'Le jeu', 'El juego', 'Il gioco', 'O jogo', 'De game', 'Gra', 'Игра', 'ゲーム', '游戏', '게임']),
('NoPicture90', ['{0} has not sent a picture after 90 s', '{0} hat nach 90 s noch kein Bild geschickt', "{0} n'a envoyé aucune image après 90 s", '{0} no ha enviado ninguna imagen tras 90 s', '{0} non ha inviato alcuna immagine dopo 90 s', '{0} não enviou nenhuma imagem após 90 s', '{0} heeft na 90 s nog geen beeld gestuurd', '{0}: brak obrazu po 90 s', '{0}: нет изображения через 90 с', '{0} から 90 秒経っても映像が届きません', '{0} 在 90 秒后仍未发送画面', '{0}이(가) 90초가 지나도 화면을 보내지 않았습니다']),
('QuitNoPicture', ['{0} quit without sending a picture', '{0} hat sich beendet, ohne ein Bild zu schicken', "{0} s'est fermé sans envoyer d'image", '{0} se cerró sin enviar ninguna imagen', '{0} si è chiuso senza inviare immagini', '{0} fechou sem enviar nenhuma imagem', '{0} is afgesloten zonder beeld te sturen', '{0}: zakończono bez wysłania obrazu', '{0}: завершение без изображения', '{0} は映像を送らずに終了しました', '{0} 未发送画面就退出了', '{0}이(가) 화면을 보내지 않고 종료되었습니다']),
('ProfileNotWritten', ['{0}: the profile could not be written', '{0}: das Profil ließ sich nicht schreiben', "{0} : impossible d'écrire le profil", '{0}: no se pudo escribir el perfil', '{0}: impossibile scrivere il profilo', '{0}: não foi possível gravar o perfil', '{0}: het profiel kon niet worden opgeslagen', '{0}: nie udało się zapisać profilu', '{0}: не удалось записать профиль', '{0}: プロファイルを書き込めませんでした', '{0}：无法写入配置文件', '{0}: 프로필을 저장할 수 없습니다']),
]


def placeholders(s):
    return sorted(set(re.findall(r'\{\d\}', s)))


def cstr(s):
    return 'L"' + s.replace('\\', '\\\\').replace('"', '\\"') + '"'


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    ids = [i for i, _ in T]
    assert len(ids) == len(set(ids)), 'duplicate id'
    for i, texts in T:
        assert len(texts) == len(LANGS), (i, len(texts))
        want = placeholders(texts[0])
        for (code, _, _), s in zip(LANGS, texts):
            assert placeholders(s) == want, (i, code, s)
            assert s.strip() or s == '', (i, code)
    h = ['// Generated by home_text_gen.py (edit the table there): ALVR Home\'s texts in its languages.',
         '#pragma once', '', '#include <initializer_list>', '#include <string>', '',
         'enum HomeTx : int {']
    h += ['    Tx%s,' % i for i in ids]
    h += ['    TxCount', '};', '',
          '// The languages: 0 = English (the default) ... HomeLanguageCount() - 1.',
          'int HomeLanguageCount();',
          'const wchar_t* HomeLanguageName(int language); // in the language itself',
          'const char* HomeLanguageCode(int language);     // "en", "de", ... (home.json settings.language)',
          'int HomeLanguageByCode(const std::string& code); // -1 if unknown',
          'void HomeSetLanguage(int language);',
          'int HomeLanguage();',
          'const wchar_t* HomeLocale(); // the language\'s locale name (dates, sorting, fonts)',
          '',
          '// A text in the current language; HomeF fills its placeholders {0}, {1}, ... with args.',
          'std::wstring HomeT(HomeTx id);',
          'std::wstring HomeF(HomeTx id, std::initializer_list<std::wstring> args);', '']
    c = ['// Generated by home_text_gen.py (edit the table there): ALVR Home\'s texts in its languages.',
         '#include "home_text.h"', '', '#include <atomic>', '', 'namespace {', '',
         'struct Language {', '    const char* code;', '    const wchar_t* name;', '    const wchar_t* locale;', '};',
         'const Language kLanguages[] = {']
    c += ['    { "%s", %s, %s },' % (code, cstr(name), cstr(loc)) for code, name, loc in LANGS]
    c += ['};', 'constexpr int kLanguageCount = %d;' % len(LANGS), '',
          'const wchar_t* const kTexts[TxCount][kLanguageCount] = {']
    for i, texts in T:
        c.append('    // %s' % i)
        c.append('    { ' + ', '.join(cstr(s) for s in texts) + ' },')
    c += ['};', '', 'std::atomic<int> g_language { 0 };', '', '} // namespace', '',
          'int HomeLanguageCount() { return kLanguageCount; }',
          'const wchar_t* HomeLanguageName(int language) { return kLanguages[language < 0 || language >= kLanguageCount ? 0 : language].name; }',
          'const char* HomeLanguageCode(int language) { return kLanguages[language < 0 || language >= kLanguageCount ? 0 : language].code; }',
          'int HomeLanguageByCode(const std::string& code) {',
          '    for (int i = 0; i < kLanguageCount; i++) {',
          '        if (code == kLanguages[i].code) {',
          '            return i;',
          '        }',
          '    }',
          '    return -1;',
          '}',
          'void HomeSetLanguage(int language) { g_language = language < 0 || language >= kLanguageCount ? 0 : language; }',
          'int HomeLanguage() { return g_language; }',
          'const wchar_t* HomeLocale() { return kLanguages[g_language].locale; }', '',
          'std::wstring HomeT(HomeTx id) { return id >= 0 && id < TxCount ? kTexts[id][g_language] : L""; }', '',
          'std::wstring HomeF(HomeTx id, std::initializer_list<std::wstring> args) {',
          '    std::wstring text = HomeT(id);',
          '    int index = 0;',
          '    for (const std::wstring& arg : args) {',
          '        const std::wstring key = L"{" + std::to_wstring(index++) + L"}";',
          '        for (size_t at = text.find(key); at != std::wstring::npos; at = text.find(key, at + arg.size())) {',
          '            text.replace(at, key.size(), arg);',
          '        }',
          '    }',
          '    return text;',
          '}', '']
    open(os.path.join(here, 'home_text.h'), 'w', encoding='utf-8-sig', newline='\r\n').write('\n'.join(h))
    open(os.path.join(here, 'home_text.cpp'), 'w', encoding='utf-8-sig', newline='\r\n').write('\n'.join(c))
    print('%d texts in %d languages' % (len(T), len(LANGS)))


main()
