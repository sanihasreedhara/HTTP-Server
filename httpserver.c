// Asgn 4: A Multi-Threaded HTTP Server

#include "connection.h"
#include "listener_socket.h"
#include "queue.h"
#include "request.h"
#include "response.h"
#include "rwlock.h"

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/stat.h>

pthread_mutex_t log_mutex = PTHREAD_MUTEX_INITIALIZER;

pthread_mutex_t lock_table_mutex
    = PTHREAD_MUTEX_INITIALIZER;

queue_t *conn_queue;

pthread_t *workers;

int num_threads = 4;

typedef struct file_lock {
    char uri[65];
    rwlock_t *lock;
    struct file_lock *next;
} file_lock_t;

file_lock_t *lock_table = NULL;

void handle_connection(int);

void handle_get(conn_t *);
void handle_put(conn_t *);
void handle_unsupported(conn_t *);

void audit_log(
    const char *method,
    const char *uri,
    int status,
    const char *request_id);

void *worker_thread(void *arg);

rwlock_t *get_lock(const char *uri);

rwlock_t *get_lock(const char *uri) {

    pthread_mutex_lock(
        &lock_table_mutex);

    file_lock_t *curr = lock_table;

    while (curr != NULL) {

        if (strcmp(curr->uri, uri)
            == 0) {

            pthread_mutex_unlock(
                &lock_table_mutex);

            return curr->lock;
        }

        curr = curr->next;
    }

    file_lock_t *new_lock =
        malloc(sizeof(file_lock_t));

    strcpy(new_lock->uri, uri);

    new_lock->lock =
        rwlock_new(WRITERS, 0);


    new_lock->next = lock_table;

    lock_table = new_lock;

    pthread_mutex_unlock(
        &lock_table_mutex);

    return new_lock->lock;
}

void audit_log(
    const char *method,
    const char *uri,
    int status,
    const char *request_id) {

    pthread_mutex_lock(
        &log_mutex);

    fprintf(stderr,
        "%s,%s,%d,%s\n",
        method,
        uri,
        status,
        request_id);

    fflush(stderr);

    pthread_mutex_unlock(
        &log_mutex);
}

void *worker_thread(void *arg) {

    (void) arg;

    while (1) {

        void *elem = NULL;

        queue_pop(
            conn_queue,
            &elem);

        int connfd =
            (int) (intptr_t) elem;

        if (connfd >= 0) {

            handle_connection(connfd);

            close(connfd);
        }
    }

    return NULL;
}

int main(int argc, char **argv) {

    int opt;

    while ((opt = getopt(
                argc,
                argv,
                "t:"))
        != -1) {

        switch (opt) {

        case 't':
            num_threads =
                atoi(optarg);
            break;

        default:
            fprintf(stderr,
                "usage: %s [-t threads] <port>\n",
                argv[0]);

            return EXIT_FAILURE;
        }
    }

    if (optind >= argc) {

        fprintf(stderr,
            "usage: %s [-t threads] <port>\n",
            argv[0]);

        return EXIT_FAILURE;
    }

    size_t port =
        (size_t) atoi(argv[optind]);

    signal(SIGPIPE, SIG_IGN);

    Listener_Socket_t *sock =
        ls_new(port);

    if (!sock) {

        warnx("cannot open socket");

        return EXIT_FAILURE;
    }

    conn_queue = queue_new(num_threads);

    workers =
        malloc(sizeof(pthread_t)
            * num_threads);

    for (int i = 0;
         i < num_threads;
         i++) {

        pthread_create(
            &workers[i],
            NULL,
            worker_thread,
            NULL);
    }

    while (1) {

        int connfd =
            ls_accept(sock);

        if (connfd >= 0) {

            queue_push(
                conn_queue,
                (void *) (intptr_t) connfd);
        }
    }

    ls_delete(&sock);

    queue_delete(&conn_queue);

    free(workers);

    return EXIT_SUCCESS;
}

void handle_connection(int connfd) {

    conn_t *conn =
        conn_new(connfd);

    const Response_t *res =
        conn_parse(conn);

    if (res != NULL) {

        conn_send_response(
            conn,
            res);

    } else {

        const Request_t *req =
            conn_get_request(conn);

        if (req == &REQUEST_GET) {

            handle_get(conn);

        } else if (req
            == &REQUEST_PUT) {

            handle_put(conn);

        } else {

            handle_unsupported(conn);
        }
    }

    conn_delete(&conn);
}

void handle_get(conn_t *conn) {

    char *uri =
        conn_get_uri(conn);

    char *request_id =
        conn_get_header(
            conn,
            "Request-Id");

    if (request_id == NULL) {

        request_id = "0";
    }

    rwlock_t *lock =
        get_lock(uri);

    reader_lock(lock);

    int fd =
        open(uri, O_RDONLY);

    if (fd < 0) {

        int status;

        const Response_t *res;

        if (errno == EACCES
            || errno == EISDIR) {

            status = 403;

            res =
                &RESPONSE_FORBIDDEN;

        } else {

            status = 404;

            res =
                &RESPONSE_NOT_FOUND;
        }

        audit_log(
            "GET",
            uri,
            status,
            request_id);

        conn_send_response(
            conn,
            res);

        reader_unlock(lock);

        return;
    }

    struct stat st;

    fstat(fd, &st);

    if (S_ISDIR(st.st_mode)) {

        audit_log(
            "GET",
            uri,
            403,
            request_id);

        conn_send_response(
            conn,
            &RESPONSE_FORBIDDEN);

        close(fd);

        reader_unlock(lock);

        return;
    }

    audit_log(
        "GET",
        uri,
        200,
        request_id);

    conn_send_file(
        conn,
        fd,
        st.st_size);

    close(fd);

    reader_unlock(lock);
}

void handle_put(conn_t *conn) {

    char *uri =
        conn_get_uri(conn);

    char *request_id =
        conn_get_header(
            conn,
            "Request-Id");

    if (request_id == NULL) {

        request_id = "0";
    }

    rwlock_t *lock =
        get_lock(uri);

    writer_lock(lock);

    bool existed =
        access(uri, F_OK)
        == 0;

    int fd = open(
        uri,
        O_CREAT
            | O_WRONLY
            | O_TRUNC,
        0600);

    if (fd < 0) {

        int status;

        const Response_t *res;

        if (errno == EACCES
            || errno == EISDIR
            || errno == ENOENT) {

            status = 403;

            res =
                &RESPONSE_FORBIDDEN;

        } else {

            status = 500;

            res =
                &RESPONSE_INTERNAL_SERVER_ERROR;
        }

        audit_log(
            "PUT",
            uri,
            status,
            request_id);

        conn_send_response(
            conn,
            res);

        writer_unlock(lock);

        return;
    }

    const Response_t *res =
        conn_recv_file(conn, fd);

    if (res != NULL) {

        audit_log(
            "PUT",
            uri,
            response_get_code(res),
            request_id);

        conn_send_response(
            conn,
            res);

        close(fd);

        writer_unlock(lock);

        return;
    }

    close(fd);

    if (existed) {

        res = &RESPONSE_OK;

    } else {

        res =
            &RESPONSE_CREATED;
    }

    audit_log(
        "PUT",
        uri,
        response_get_code(res),
        request_id);

    conn_send_response(
        conn,
        res);

    writer_unlock(lock);
}

void handle_unsupported(conn_t *conn) {

    conn_send_response(
        conn,
        &RESPONSE_NOT_IMPLEMENTED);
}
