FROM python:3.11-slim

WORKDIR /app

COPY requirements.txt .
RUN pip install --no-cache-dir -r requirements.txt

COPY app.py .

# Storage will actually be a mounted volume at runtime (see docker-compose),
# but create the directory so the app doesn't fail if run standalone
RUN mkdir -p storage

EXPOSE 5000

# INSTANCE_ID gets overridden per-container via docker-compose environment vars
ENV INSTANCE_ID=unknown

CMD ["python", "app.py", "5000"]