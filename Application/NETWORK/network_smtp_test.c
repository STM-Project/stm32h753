#include "network_smtp_test.h"
#include "network_log.h"
#include "network_tls_client.h"
#include "http_settings_model.h"
#include "FreeRTOS.h"
#include "task.h"
#include "lwip.h"
#include "lwip/apps/sntp.h"
#include "lwip/sockets.h"
#include "lwip/tcpip.h"
#include "mbedtls/base64.h"
#include "mbedtls/net_sockets.h"
#include "mbedtls/platform_util.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"

#include <stdio.h>
#include <string.h>

#include "network_smtp_roots.h"

enum { SMTP_TIMEOUT_MS = 10000, SMTP_RECIPIENTS = 8 };
typedef struct
{
	char host[96], login[41], password[41];
	char recipient[SMTP_RECIPIENTS][41];
	unsigned count;
	int starttls;
} MailRequest;

typedef struct
{
	mbedtls_net_context net;
	mbedtls_ssl_context tls;
	int encrypted;
} MailConnection;

static MailRequest request;
static int busy;
static const char *status = "Test poczty nie byl jeszcze uruchomiony.";

static char transcript[2048];
static size_t transcript_used;

static void log_line(const char *text)
{
	size_t length = strlen(text);
	taskENTER_CRITICAL();
	if (length + 1U <= sizeof transcript - transcript_used)
	{
		memcpy(transcript + transcript_used, text, length);
		transcript_used += length;
		transcript[transcript_used++] = '\n';
	}
	taskEXIT_CRITICAL();

	const char *detail = strncmp(text, "SMTP: ", 6U) == 0 ? text + 6 : text;
	DbgVarDma(1, 160, "\r\n[LAN] SMTP: %s", detail);
}

size_t NetworkSmtpTestReadLog(char *out, size_t capacity)
{
	if (!capacity)
		return 0;
	taskENTER_CRITICAL();
	const char *text = transcript_used ? transcript : "Brak sesji SMTP.\n";
	size_t length = transcript_used ? transcript_used : strlen(text);
	if (length >= capacity)
		length = capacity - 1U;
	memcpy(out, text, length);
	out[length] = '\0';
	taskEXIT_CRITICAL();
	return length;
}

static int log_reply(const char *step, int code)
{
	char line[96];
	if (code < 0)
		snprintf(line, sizeof line, "%s: brak poprawnej odpowiedzi", step);
	else
		snprintf(line, sizeof line, "%s: %d", step, code);
	log_line(line);
	return code;
}

static void start_sntp(void *argument)
{
	(void)argument;
	if (!sntp_enabled())
	{
		sntp_setoperatingmode(SNTP_OPMODE_POLL);
		sntp_setservername(0, "time.google.com");
		sntp_init();
	}
}

static int send_text(MailConnection *connection, const char *text, size_t length)
{
	while (length)
	{
		int count = connection->encrypted
			? mbedtls_ssl_write(&connection->tls, (const unsigned char *)text, length)
			: mbedtls_net_send(&connection->net, (const unsigned char *)text, length);
		if (count <= 0)
			return 0;
		text += count;
		length -= (size_t)count;
	}
	return 1;
}

static int reply(MailConnection *connection)
{
	int code = -1;
	TickType_t started = xTaskGetTickCount();
	for (unsigned lines = 0; lines < 64U; ++lines)
	{
		unsigned char prefix[4];
		unsigned used = 0;
		for (;;)
		{
			if (used >= 512U || xTaskGetTickCount() - started >= pdMS_TO_TICKS(SMTP_TIMEOUT_MS))
				return -1;
			unsigned char byte;
			int count = connection->encrypted ? mbedtls_ssl_read(&connection->tls, &byte, 1)
				: mbedtls_net_recv_timeout(&connection->net, &byte, 1, SMTP_TIMEOUT_MS);
			if (count != 1)
				return -1;
			if (byte == '\n')
				break;
			if (used < sizeof prefix)
				prefix[used] = byte;
			++used;
		}
		if (used < sizeof prefix || prefix[0] < '2' || prefix[0] > '5' ||
		    prefix[1] < '0' || prefix[1] > '9' || prefix[2] < '0' || prefix[2] > '9')
			return -1;
		int next = (prefix[0] - '0') * 100 + (prefix[1] - '0') * 10 + prefix[2] - '0';
		if (code != -1 && code != next)
			return -1;
		code = next;
		if (prefix[3] == ' ')
			return code;
		if (prefix[3] != '-')
			return -1;
	}
	return -1;
}

static int command(MailConnection *connection, const char *step, const char *text)
{
	return log_reply(step, send_text(connection, text, strlen(text)) ? reply(connection) : -1);
}

static int auth_value(MailConnection *connection, const char *value, int expected)
{
	unsigned char encoded[64];
	size_t length;
	if (mbedtls_base64_encode(encoded, sizeof encoded - 2U, &length,
	                         (const unsigned char *)value, strlen(value)))
		return 0;
	encoded[length++] = '\r';
	encoded[length++] = '\n';
	int sent = send_text(connection, (const char *)encoded, length);
	mbedtls_platform_zeroize(encoded, sizeof encoded);
	return log_reply("AUTH", sent ? reply(connection) : -1) == expected;
}

static const char *mail_transaction(MailConnection *connection)
{
	if (command(connection, "AUTH LOGIN", "AUTH LOGIN\r\n") != 334 ||
	    !auth_value(connection, request.login, 334) ||
	    !auth_value(connection, request.password, 235))
		return "SMTP: serwer odrzucil logowanie lub nie obsluguje AUTH LOGIN.";

	char line[128];
	snprintf(line, sizeof line, "MAIL FROM:<%s>\r\n", request.login);
	if (command(connection, "MAIL FROM", line) != 250)
		return "SMTP: serwer odrzucil nadawce.";
	for (unsigned i = 0; i < request.count; ++i)
	{
		snprintf(line, sizeof line, "RCPT TO:<%s>\r\n", request.recipient[i]);
		int code = command(connection, "RCPT TO", line);
		if (code != 250 && code != 251)
			return "SMTP: serwer odrzucil co najmniej jednego odbiorce.";
	}
	if (command(connection, "DATA", "DATA\r\n") != 354)
		return "SMTP: serwer odrzucil polecenie DATA.";

	snprintf(line, sizeof line, "From: <%s>\r\nTo: ", request.login);
	if (!send_text(connection, line, strlen(line)))
		return "SMTP: przerwano wysylanie wiadomosci.";
	for (unsigned i = 0; i < request.count; ++i)
	{
		snprintf(line, sizeof line, "%s<%s>", i ? ",\r\n " : "", request.recipient[i]);
		if (!send_text(connection, line, strlen(line)))
			return "SMTP: przerwano wysylanie wiadomosci.";
	}
	static const char body[] = "\r\nSubject: Test SMTP STM32H753\r\n"
		"MIME-Version: 1.0\r\nContent-Type: text/plain; charset=us-ascii\r\n\r\n"
		"Wiadomosc testowa wyslana z panelu STM32H753.\r\n.\r\n";
	if (command(connection, "Koniec DATA", body) != 250)
		return "SMTP: brak potwierdzenia przyjecia wiadomosci.";
	(void)command(connection, "QUIT", "QUIT\r\n");
	return "SMTP: serwer przyjal wiadomosc testowa.";
}

static const char *send_mail(void)
{
	if (!NetworkTLSReady())
		return "SMTP: Ethernet lub TLS jeszcze nie jest gotowy.";
	LOCK_TCPIP_CORE();
	int linked = netif_default && netif_is_up(netif_default) && netif_is_link_up(netif_default);
	UNLOCK_TCPIP_CORE();
	if (!linked)
		return "SMTP: brak polaczenia Ethernet.";

	if (!NetworkTLSHasDate())
	{
		log_line("Oczekiwanie na czas SNTP.");
		if (tcpip_callback(start_sntp, NULL) != ERR_OK)
			return "SMTP: nie mozna uruchomic synchronizacji czasu.";
		for (unsigned i = 0; i < 20U && !NetworkTLSHasDate(); ++i)
			vTaskDelay(pdMS_TO_TICKS(1000));
		if (!NetworkTLSHasDate())
			return "SMTP: brak czasu SNTP potrzebnego do sprawdzenia certyfikatu.";
	}

	MailConnection connection = { 0 };
	mbedtls_ssl_config config;
	mbedtls_x509_crt roots;
	mbedtls_net_init(&connection.net);
	mbedtls_ssl_init(&connection.tls);
	mbedtls_ssl_config_init(&config);
	mbedtls_x509_crt_init(&roots);

	const char *result = "SMTP: nie mozna przygotowac TLS.";
	if (mbedtls_x509_crt_parse(&roots, smtp_roots, sizeof smtp_roots) != 0 ||
	    mbedtls_ssl_config_defaults(&config, MBEDTLS_SSL_IS_CLIENT,
	                                MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT))
		goto done;
	mbedtls_ssl_conf_min_version(&config, MBEDTLS_SSL_MAJOR_VERSION_3, MBEDTLS_SSL_MINOR_VERSION_3);
	mbedtls_ssl_conf_authmode(&config, MBEDTLS_SSL_VERIFY_REQUIRED);
	mbedtls_ssl_conf_ca_chain(&config, &roots, NULL);
	mbedtls_ssl_conf_rng(&config, NetworkTLSRandom, NULL);
	mbedtls_ssl_conf_read_timeout(&config, SMTP_TIMEOUT_MS);
	if (mbedtls_ssl_setup(&connection.tls, &config) ||
	    mbedtls_ssl_set_hostname(&connection.tls, request.host))
		goto done;

	result = "SMTP: nie mozna polaczyc sie z zapisanym serwerem.";
	log_line(request.starttls ? "TCP: port 587." : "TCP: port 465.");
	if (mbedtls_net_connect(&connection.net, request.host, request.starttls ? "587" : "465",
	                        MBEDTLS_NET_PROTO_TCP))
		goto done;
#if LWIP_SO_SNDRCVTIMEO_NONSTANDARD
	int timeout = SMTP_TIMEOUT_MS;
#else
	struct timeval timeout = { .tv_sec = SMTP_TIMEOUT_MS / 1000 };
#endif
	if (lwip_setsockopt(connection.net.fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout))
		goto done;

	if (request.starttls)
	{
		result = "SMTP: serwer nie zaakceptowal STARTTLS.";
		if (log_reply("Powitanie", reply(&connection)) != 220 || command(&connection, "EHLO", "EHLO stm32h753\r\n") != 250 ||
		    command(&connection, "STARTTLS", "STARTTLS\r\n") != 220)
			goto done;
	}
	result = "SMTP: nie udalo sie zweryfikowac certyfikatu lub nawiazac TLS.";
	mbedtls_ssl_set_bio(&connection.tls, &connection.net, mbedtls_net_send,
	                   mbedtls_net_recv, mbedtls_net_recv_timeout);
	if (mbedtls_ssl_handshake(&connection.tls))
		goto done;
	connection.encrypted = 1;
	log_line("TLS: polaczenie nawiazane, certyfikat serwera zweryfikowany.");
	result = "SMTP: brak poprawnego powitania lub odpowiedzi EHLO.";
	if ((!request.starttls && log_reply("Powitanie", reply(&connection)) != 220) ||
	    command(&connection, "EHLO", "EHLO stm32h753\r\n") != 250)
		goto done;
	result = mail_transaction(&connection);
done:
	mbedtls_ssl_free(&connection.tls);
	mbedtls_net_free(&connection.net);
	mbedtls_ssl_config_free(&config);
	mbedtls_x509_crt_free(&roots);
	return result;
}

static void smtp_task(void *argument)
{
	(void)argument;
	const char *result = send_mail();
	log_line(result);
	mbedtls_platform_zeroize(&request, sizeof request);
	taskENTER_CRITICAL();
	status = result;
	busy = 0;
	taskEXIT_CRITICAL();
	vTaskDelete(NULL);
}

static int copy_address(char *out, size_t size, const char *value, int mailbox)
{
	if (!value || !*value || strlen(value) >= size)
		return 0;
	const char *at = strchr(value, '@');
	if (mailbox && (!at || at == value || !at[1] || strchr(at + 1, '@')))
		return 0;
	for (const char *p = value; *p; ++p)
		if ((unsigned char)*p <= 32U || (unsigned char)*p > 126U || strchr("<>,\"\\", *p) ||
		    (!mailbox && !strchr("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-", *p)))
			return 0;
	strcpy(out, value);
	return 1;
}

const char *NetworkSmtpTestStatus(void)
{
	taskENTER_CRITICAL();
	const char *result = status;
	taskEXIT_CRITICAL();
	return result;
}

const char *NetworkSmtpTestStart(void)
{
	/* Only the settings owner task calls Start and reads the saved model. */
	taskENTER_CRITICAL();
	int active = busy;
	taskEXIT_CRITICAL();
	if (active)
		return "SMTP: poprzedni test jest w toku.";

	uint16_t instance;
	const HTTP_SettingPage *page = HTTP_SettingsCatalogFind("/maskimail", &instance);
	const char *mode = HTTP_SettingsGetSaved(page, 0, "n_s_email_tryb_000");
	if (mode && strcmp(mode, "0"))
		return "Test SMTP wymaga zapisanego trybu LAN.";
	const char *port = HTTP_SettingsGetSaved(page, 0, "n_s_email_port_000");
	if (!port || (strcmp(port, "465") && strcmp(port, "587")))
		return "Zapisz port 465 (SMTPS) lub 587 (STARTTLS) w ustawieniach poczty.";

	MailRequest snapshot = { .starttls = strcmp(port, "587") == 0 };
	if (!copy_address(snapshot.host, sizeof snapshot.host,
	                  HTTP_SettingsGetSaved(page, 0, "n_s_email_ip_000"), 0) ||
	    !copy_address(snapshot.login, sizeof snapshot.login,
	                  HTTP_SettingsGetSaved(page, 0, "n_s_email_nad_000"), 1))
		return "Zapisz nazwe serwera SMTP i adres skrzynki nadawczej.";

	for (unsigned i = 0; i < SMTP_RECIPIENTS; ++i)
	{
		char field[] = "n_s_email_odb1_000";
		field[13] = (char)('1' + i);
		const char *address = HTTP_SettingsGetSaved(page, 0, field);
		if (!address || !*address)
			continue;
		if (!copy_address(snapshot.recipient[snapshot.count], sizeof snapshot.recipient[0], address, 1))
			return "Sprawdz zapisane adresy odbiorcow.";
		++snapshot.count;
	}
	if (!snapshot.count)
		return "Zapisz co najmniej jednego odbiorce testu.";
	const char *password = HTTP_SettingsGetSaved(page, 0, "n_s_email_has_000");
	if (!password || !*password || strlen(password) >= sizeof snapshot.password)
		return "Zapisz haslo skrzynki nadawczej.";

	strcpy(snapshot.password, password);
	request = snapshot;
	mbedtls_platform_zeroize(&snapshot, sizeof snapshot);
	taskENTER_CRITICAL();
	transcript_used = 0;
	busy = 1;
	status = "SMTP: wysylka testowa w toku.";
	taskEXIT_CRITICAL();
	log_line("Start testu SMTP przez Ethernet.");
	if (xTaskCreate(smtp_task, "SMTP test", 8192, NULL, tskIDLE_PRIORITY + 1U, NULL) != pdPASS)
	{
		mbedtls_platform_zeroize(&request, sizeof request);
		taskENTER_CRITICAL();
		busy = 0;
		status = "SMTP: brak pamieci na zadanie testowe.";
		taskEXIT_CRITICAL();
		log_line("SMTP: brak pamieci na zadanie testowe.");
	}
	return NetworkSmtpTestStatus();
}
