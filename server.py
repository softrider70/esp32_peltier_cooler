#!/usr/bin/env python3
"""
DSM API für ESP32 Cooler Integration (Python HTTP-Server)
Empfang und Abruf von Energie-Verbrauchsdaten auf Port 8080

POST: Daten von ESP32 empfangen und speichern
GET: Daten an ESP32 zurückgeben
"""

from http.server import HTTPServer, BaseHTTPRequestHandler
import json
import os
import datetime
import sys
import signal
import logging
from urllib.parse import urlparse, parse_qs

# Konfiguration
BASE_DIR = '/volume1/web/espcooler_data'
SESSIONS_DIR = os.path.join(BASE_DIR, 'sessions')
STATS_DIR = os.path.join(BASE_DIR, 'stats')
PORT = 8080
PID_FILE = '/tmp/espcooler_server.pid'
LOG_FILE = '/tmp/espcooler_server.log'

# Logging konfigurieren
logging.basicConfig(
    level=logging.INFO,
    format='%(asctime)s - %(levelname)s - %(message)s',
    handlers=[
        logging.FileHandler(LOG_FILE),
        logging.StreamHandler(sys.stdout)
    ]
)
logger = logging.getLogger(__name__)

# Verzeichnisse erstellen falls nicht vorhanden
os.makedirs(SESSIONS_DIR, exist_ok=True)
os.makedirs(STATS_DIR, exist_ok=True)

# Globaler Server-Referenz für sauberes Beenden
server = None

# Anlaufschutz: Prüfen ob bereits eine Instanz läuft
def check_single_instance():
    if os.path.exists(PID_FILE):
        try:
            with open(PID_FILE, 'r') as f:
                old_pid = int(f.read().strip())
            # Prüfen ob Prozess noch läuft
            try:
                os.kill(old_pid, 0)  # Signal 0 prüft ob Prozess existiert
                logger.error(f'Server läuft bereits mit PID {old_pid}')
                sys.exit(1)
            except OSError:
                # Prozess läuft nicht mehr, PID-File löschen
                os.remove(PID_FILE)
                logger.info(f'Alte PID-Datei entfernt (PID {old_pid} nicht aktiv)')
        except (ValueError, IOError) as e:
            logger.warning(f'Fehler beim Prüfen der PID-Datei: {e}')
    # PID-File erstellen
    with open(PID_FILE, 'w') as f:
        f.write(str(os.getpid()))
    logger.info(f'PID-Datei erstellt: {PID_FILE} (PID {os.getpid()})')

# Signal-Handler für sauberes Beenden
def signal_handler(signum, frame):
    global server
    logger.info(f'Signal {signum} empfangen, Server wird beendet...')
    if server:
        server.shutdown()
        server.server_close()
    # PID-File löschen
    if os.path.exists(PID_FILE):
        os.remove(PID_FILE)
    logger.info('Server beendet')
    sys.exit(0)

signal.signal(signal.SIGINT, signal_handler)
signal.signal(signal.SIGTERM, signal_handler)

check_single_instance()

class APIHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def __init__(self, *args, **kwargs):
        # Timeout für die Antwort setzen
        self.timeout = 10
        super().__init__(*args, **kwargs)

    def _set_headers(self, status=200, content_length=0):
        self.send_response(status)
        self.send_header('Content-Type', 'application/json')
        if content_length > 0:
            self.send_header('Content-Length', str(content_length))
        self.send_header('Access-Control-Allow-Origin', '*')
        self.send_header('Access-Control-Allow-Methods', 'POST, GET')
        self.send_header('Access-Control-Allow-Headers', 'Content-Type')
        self.end_headers()

    def do_OPTIONS(self):
        self._set_headers(200)

    def do_POST(self):
        # POST: Daten empfangen und speichern
        try:
            content_length = int(self.headers['Content-Length'])
            post_data = self.rfile.read(content_length)
            data = json.loads(post_data.decode('utf-8'))

            if not data:
                response = json.dumps({'error': 'Invalid JSON'}).encode('utf-8')
                self._set_headers(400, len(response))
                self.wfile.write(response)
                logger.warning(f'Invalid JSON empfangen von {self.client_address[0]}')
                return

            logger.info(f'POST empfangen von {self.client_address[0]}: {len(data.get("sessions", []))} Sessions')

            # Sessions speichern (eine Datei pro Tag) mit Retry
            if 'sessions' in data and isinstance(data['sessions'], list):
                for session in data['sessions']:
                    timestamp = session.get('timestamp', 0)
                    dt = datetime.datetime.fromtimestamp(timestamp)
                    date_str = dt.strftime('%Y-%m-%d')
                    filename = date_str + '_sessions.json'
                    filepath = os.path.join(SESSIONS_DIR, filename)

                    # Retry für Datei-IO
                    max_retries = 3
                    for attempt in range(max_retries):
                        try:
                            # Existierende Daten laden
                            existing_sessions = []
                            if os.path.exists(filepath):
                                with open(filepath, 'r') as f:
                                    existing_sessions = json.load(f)

                            # Duplikate überspringen (basierend auf Timestamp)
                            existing_timestamps = {s.get('timestamp') for s in existing_sessions}
                            if timestamp not in existing_timestamps:
                                existing_sessions.append(session)
                                # Speichern
                                with open(filepath, 'w') as f:
                                    json.dump(existing_sessions, f, indent=2)
                            break  # Erfolgreich, Retry beenden
                        except (IOError, json.JSONDecodeError) as e:
                            if attempt == max_retries - 1:
                                logger.error(f'Fehler beim Speichern von Session {timestamp} (Attempt {attempt + 1}/{max_retries}): {e}')
                            else:
                                logger.warning(f'Fehler beim Speichern von Session {timestamp} (Attempt {attempt + 1}/{max_retries}): {e}, Retry...')

            # Stats speichern mit Retry
            if 'stats' in data:
                date = datetime.datetime.now().strftime('%Y-%m-%d')
                filename = date + '_stats.json'
                filepath = os.path.join(STATS_DIR, filename)

                max_retries = 3
                for attempt in range(max_retries):
                    try:
                        with open(filepath, 'w') as f:
                            json.dump(data['stats'], f, indent=2)
                        break  # Erfolgreich, Retry beenden
                    except IOError as e:
                        if attempt == max_retries - 1:
                            logger.error(f'Fehler beim Speichern von Stats (Attempt {attempt + 1}/{max_retries}): {e}')
                        else:
                            logger.warning(f'Fehler beim Speichern von Stats (Attempt {attempt + 1}/{max_retries}): {e}, Retry...')

            response = json.dumps({'success': True, 'message': 'Data saved'}).encode('utf-8')
            self._set_headers(200, len(response))
            self.wfile.write(response)
            logger.info(f'Daten erfolgreich gespeichert von {self.client_address[0]}')

        except Exception as e:
            response = json.dumps({'error': str(e)}).encode('utf-8')
            self._set_headers(500, len(response))
            self.wfile.write(response)
            logger.error(f'POST Fehler von {self.client_address[0]}: {e}')

    def do_GET(self):
        # GET: Daten abrufen oder firmware.bin servieren
        try:
            parsed = urlparse(self.path)
            params = parse_qs(parsed.query)
            action = params.get('action', [''])[0]

            # OTA: firmware.bin servieren
            if parsed.path == '/firmware.bin':
                firmware_path = os.path.join(os.path.dirname(__file__), 'firmware.bin')
                if os.path.exists(firmware_path):
                    self.send_response(200)
                    self.send_header('Content-Type', 'application/octet-stream')
                    self.send_header('Content-Length', str(os.path.getsize(firmware_path)))
                    self.end_headers()
                    with open(firmware_path, 'rb') as f:
                        self.wfile.write(f.read())
                    logger.info(f'firmware.bin gesendet an {self.client_address[0]}')
                else:
                    self.send_response(404)
                    self.end_headers()
                    logger.warning(f'firmware.bin nicht gefunden von {self.client_address[0]}')
                return

            # Leere action-Werte behandeln
            if not action or action == '':
                logger.warning(f'Leere action von {self.client_address[0]}, verwende Default (list)')
                action = 'list'

            logger.info(f'GET empfangen von {self.client_address[0]}: action={action}')

            if action == 'list':
                # Nur Sessions von heute und letztem Tag zurückgeben, chronologisch sortiert
                sessions = []
                today = datetime.datetime.now().strftime('%Y-%m-%d')
                yesterday = (datetime.datetime.now() - datetime.timedelta(days=1)).strftime('%Y-%m-%d')
                relevant_dates = [yesterday, today]

                for date_str in relevant_dates:
                    filename = date_str + '_sessions.json'
                    filepath = os.path.join(SESSIONS_DIR, filename)
                    if os.path.exists(filepath):
                        try:
                            with open(filepath, 'r') as f:
                                day_sessions = json.load(f)
                                sessions.extend(day_sessions)
                        except (IOError, json.JSONDecodeError) as e:
                            logger.warning(f'Fehler beim Laden von {filename}: {e}')

                # Chronologisch sortieren (nach Timestamp)
                sessions.sort(key=lambda x: x.get('timestamp', 0))

                response = json.dumps({'sessions': sessions}).encode('utf-8')
                self._set_headers(200, len(response))
                self.wfile.write(response)
                logger.info(f'{len(sessions)} Sessions zurückgegeben an {self.client_address[0]}')

            elif action == 'stats':
                # Nur Stats von heute zurückgeben
                date = datetime.datetime.now().strftime('%Y-%m-%d')
                filename = date + '_stats.json'
                filepath = os.path.join(STATS_DIR, filename)

                stats = None
                if os.path.exists(filepath):
                    try:
                        with open(filepath, 'r') as f:
                            stats = json.load(f)
                    except (IOError, json.JSONDecodeError) as e:
                        logger.warning(f'Fehler beim Laden von Stats: {e}')

                response = json.dumps({'stats': stats}).encode('utf-8')
                self._set_headers(200, len(response))
                self.wfile.write(response)
                logger.info(f'Stats zurückgegeben an {self.client_address[0]}')

            elif action == 'all':
                # Sessions von heute und letztem Tag + Stats von heute zurückgeben
                sessions = []
                today = datetime.datetime.now().strftime('%Y-%m-%d')
                yesterday = (datetime.datetime.now() - datetime.timedelta(days=1)).strftime('%Y-%m-%d')
                relevant_dates = [yesterday, today]

                for date_str in relevant_dates:
                    filename = date_str + '_sessions.json'
                    filepath = os.path.join(SESSIONS_DIR, filename)
                    if os.path.exists(filepath):
                        try:
                            with open(filepath, 'r') as f:
                                day_sessions = json.load(f)
                                sessions.extend(day_sessions)
                        except (IOError, json.JSONDecodeError) as e:
                            logger.warning(f'Fehler beim Laden von {filename}: {e}')

                # Chronologisch sortieren (nach Timestamp)
                sessions.sort(key=lambda x: x.get('timestamp', 0))

                # Stats von heute
                stats = None
                stats_filename = today + '_stats.json'
                stats_filepath = os.path.join(STATS_DIR, stats_filename)
                if os.path.exists(stats_filepath):
                    try:
                        with open(stats_filepath, 'r') as f:
                            stats = json.load(f)
                    except (IOError, json.JSONDecodeError) as e:
                        logger.warning(f'Fehler beim Laden von Stats: {e}')

                response = json.dumps({'sessions': sessions, 'stats': stats}).encode('utf-8')
                self._set_headers(200, len(response))
                self.wfile.write(response)
                logger.info(f'{len(sessions)} Sessions + Stats zurückgegeben an {self.client_address[0]}')

            else:
                response = json.dumps({'error': 'Method not allowed'}).encode('utf-8')
                self._set_headers(405, len(response))
                self.wfile.write(response)
                logger.warning(f'Ungültige Action: {action} von {self.client_address[0]}')

        except Exception as e:
            response = json.dumps({'error': str(e)}).encode('utf-8')
            self._set_headers(500, len(response))
            self.wfile.write(response)
            logger.error(f'GET Fehler von {self.client_address[0]}: {e}')

    def log_message(self, format, *args):
        # Logging aktiviert
        logger.info(f'{self.client_address[0]} - {format % args}')

def run_server():
    global server
    try:
        # HTTPServer mit Timeout und Verbindungslimits
        server = HTTPServer(('0.0.0.0', PORT), APIHandler)
        server.timeout = 30  # Timeout für Accept
        logger.info(f'Server läuft auf Port {PORT}')
        logger.info(f'Logs werden nach {LOG_FILE} geschrieben')
        server.serve_forever()
    except KeyboardInterrupt:
        logger.info('Keyboard Interrupt empfangen')
    except Exception as e:
        logger.error(f'Server Fehler: {e}')
    finally:
        # Cleanup
        if server:
            server.server_close()
        if os.path.exists(PID_FILE):
            os.remove(PID_FILE)
        logger.info('Server beendet')

if __name__ == '__main__':
    run_server()
