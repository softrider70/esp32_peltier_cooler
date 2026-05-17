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
from urllib.parse import urlparse, parse_qs

# Konfiguration
BASE_DIR = '/volume1/web/espcooler_data'
SESSIONS_DIR = os.path.join(BASE_DIR, 'sessions')
STATS_DIR = os.path.join(BASE_DIR, 'stats')
PORT = 8080
PID_FILE = '/tmp/espcooler_server.pid'

# Verzeichnisse erstellen falls nicht vorhanden
os.makedirs(SESSIONS_DIR, exist_ok=True)
os.makedirs(STATS_DIR, exist_ok=True)

# Anlaufschutz: Prüfen ob bereits eine Instanz läuft
def check_single_instance():
    if os.path.exists(PID_FILE):
        try:
            with open(PID_FILE, 'r') as f:
                old_pid = int(f.read().strip())
            # Prüfen ob Prozess noch läuft
            try:
                os.kill(old_pid, 0)  # Signal 0 prüft ob Prozess existiert
                print(f'Server läuft bereits mit PID {old_pid}')
                sys.exit(0)
            except OSError:
                # Prozess läuft nicht mehr, PID-File löschen
                os.remove(PID_FILE)
        except (ValueError, IOError):
            pass
    # PID-File erstellen
    with open(PID_FILE, 'w') as f:
        f.write(str(os.getpid()))

check_single_instance()

class APIHandler(BaseHTTPRequestHandler):
    def _set_headers(self, status=200):
        self.send_response(status)
        self.send_header('Content-Type', 'application/json')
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
                self._set_headers(400)
                self.wfile.write(json.dumps({'error': 'Invalid JSON'}).encode('utf-8'))
                return

            # Sessions speichern (eine Datei pro Tag)
            if 'sessions' in data and isinstance(data['sessions'], list):
                for session in data['sessions']:
                    timestamp = session.get('timestamp', 0)
                    dt = datetime.datetime.fromtimestamp(timestamp)
                    date_str = dt.strftime('%Y-%m-%d')
                    filename = date_str + '_sessions.json'
                    filepath = os.path.join(SESSIONS_DIR, filename)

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

            # Stats speichern
            if 'stats' in data:
                date = datetime.datetime.now().strftime('%Y-%m-%d')
                filename = date + '_stats.json'
                filepath = os.path.join(STATS_DIR, filename)
                with open(filepath, 'w') as f:
                    json.dump(data['stats'], f, indent=2)

            self._set_headers(200)
            self.wfile.write(json.dumps({'success': True, 'message': 'Data saved'}).encode('utf-8'))

        except Exception as e:
            self._set_headers(500)
            self.wfile.write(json.dumps({'error': str(e)}).encode('utf-8'))

    def do_GET(self):
        # GET: Daten abrufen
        try:
            parsed = urlparse(self.path)
            params = parse_qs(parsed.query)
            action = params.get('action', [''])[0]

            if action == 'list' or action == '':
                # Nur Sessions von heute und letztem Tag zurückgeben, chronologisch sortiert
                sessions = []
                today = datetime.datetime.now().strftime('%Y-%m-%d')
                yesterday = (datetime.datetime.now() - datetime.timedelta(days=1)).strftime('%Y-%m-%d')
                relevant_dates = [yesterday, today]

                for date_str in relevant_dates:
                    filename = date_str + '_sessions.json'
                    filepath = os.path.join(SESSIONS_DIR, filename)
                    if os.path.exists(filepath):
                        with open(filepath, 'r') as f:
                            day_sessions = json.load(f)
                            sessions.extend(day_sessions)

                # Chronologisch sortieren (nach Timestamp)
                sessions.sort(key=lambda x: x.get('timestamp', 0))

                self._set_headers(200)
                self.wfile.write(json.dumps({'sessions': sessions}).encode('utf-8'))

            elif action == 'stats':
                # Nur Stats von heute zurückgeben
                date = datetime.datetime.now().strftime('%Y-%m-%d')
                filename = date + '_stats.json'
                filepath = os.path.join(STATS_DIR, filename)

                stats = None
                if os.path.exists(filepath):
                    with open(filepath, 'r') as f:
                        stats = json.load(f)

                self._set_headers(200)
                self.wfile.write(json.dumps({'stats': stats}).encode('utf-8'))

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
                        with open(filepath, 'r') as f:
                            day_sessions = json.load(f)
                            sessions.extend(day_sessions)

                # Chronologisch sortieren (nach Timestamp)
                sessions.sort(key=lambda x: x.get('timestamp', 0))

                # Stats von heute
                stats = None
                stats_filename = today + '_stats.json'
                stats_filepath = os.path.join(STATS_DIR, stats_filename)
                if os.path.exists(stats_filepath):
                    with open(stats_filepath, 'r') as f:
                        stats = json.load(f)

                self._set_headers(200)
                self.wfile.write(json.dumps({'sessions': sessions, 'stats': stats}).encode('utf-8'))

            else:
                self._set_headers(405)
                self.wfile.write(json.dumps({'error': 'Method not allowed'}).encode('utf-8'))

        except Exception as e:
            self._set_headers(500)
            self.wfile.write(json.dumps({'error': str(e)}).encode('utf-8'))

    def log_message(self, format, *args):
        # Logging deaktivieren
        pass

def run_server():
    server = HTTPServer(('0.0.0.0', PORT), APIHandler)
    print(f'Server läuft auf Port {PORT}')
    server.serve_forever()

if __name__ == '__main__':
    run_server()
