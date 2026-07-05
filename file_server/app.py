import os
import sys
import logging
from flask import Flask, request, send_from_directory, jsonify, abort
from werkzeug.utils import secure_filename

STORAGE_DIR = os.path.abspath(os.path.join(os.path.dirname(__file__), "storage"))
os.makedirs(STORAGE_DIR, exist_ok=True)

app = Flask(__name__)

# Give each instance an identity so we can see who served a request
INSTANCE_ID = os.environ.get("INSTANCE_ID", "unknown")

logging.basicConfig(
    level=logging.INFO,
    format=f"[instance={INSTANCE_ID}] %(asctime)s %(levelname)s %(message)s",
)
log = logging.getLogger(__name__)


@app.route("/upload", methods=["POST"])
def upload():
    if "file" not in request.files:
        abort(400, description="No file part in request (expected field name 'file')")

    file = request.files["file"]
    if file.filename == "":
        abort(400, description="Empty filename")

    filename = secure_filename(file.filename)
    dest_path = os.path.join(STORAGE_DIR, filename)
    file.save(dest_path)

    log.info(f"Uploaded file: {filename} ({os.path.getsize(dest_path)} bytes)")
    return jsonify({
        "status": "ok",
        "filename": filename,
        "served_by": INSTANCE_ID
    }), 201


@app.route("/download/<path:filename>", methods=["GET"])
def download(filename):
    safe_name = secure_filename(filename)
    file_path = os.path.join(STORAGE_DIR, safe_name)

    if not os.path.isfile(file_path):
        abort(404, description=f"File '{safe_name}' not found")

    log.info(f"Download requested: {safe_name}")
    return send_from_directory(STORAGE_DIR, safe_name, as_attachment=True)


@app.route("/list", methods=["GET"])
def list_files():
    files = sorted(os.listdir(STORAGE_DIR))
    files = [f for f in files if f != ".gitkeep"]
    return jsonify({
        "files": files,
        "count": len(files),
        "served_by": INSTANCE_ID
    })


@app.route("/health", methods=["GET"])
def health():
    # Phase 3's load balancer will hit this endpoint
    return jsonify({"status": "healthy", "instance": INSTANCE_ID}), 200


if __name__ == "__main__":
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 5000
    app.run(host="0.0.0.0", port=port)