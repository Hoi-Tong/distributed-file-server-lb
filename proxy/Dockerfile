FROM gcc:latest

WORKDIR /app

COPY proxy_v4.c .

RUN gcc -o proxy proxy_v4.c -lpthread

EXPOSE 8080

CMD ["./proxy"]