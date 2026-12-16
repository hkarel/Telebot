#include "processing.h"

#include "trigger.h"
#include "functions.h"
#include "group_chat.h"

#include "shared/break_point.h"
#include "shared/utils.h"
#include "shared/logger/logger.h"
#include "shared/logger/format.h"
#include "shared/config/appl_conf.h"

#include <QTextCodec>
#include <random>

#define log_error_m   alog::logger().error  (alog_line_location, "Processing")
#define log_warn_m    alog::logger().warn   (alog_line_location, "Processing")
#define log_info_m    alog::logger().info   (alog_line_location, "Processing")
#define log_verbose_m alog::logger().verbose(alog_line_location, "Processing")
#define log_debug_m   alog::logger().debug  (alog_line_location, "Processing")
#define log_debug2_m  alog::logger().debug2 (alog_line_location, "Processing")

namespace tbot {

using namespace std;

QMutex Processing::_threadLock;
QWaitCondition Processing::_threadCond;
QList<MessageData::Ptr> Processing::_updates;
QMap<Processing::TemporaryKey, steady_timer> Processing::_temporaryNewUsers;
QMap<QString, Processing::MediaGroup> Processing::_mediaGroups;
Processing::VerifyAdmin::List Processing::_verifyAdmins;

Processing::Processing()
{}

bool Processing::init(qint64 botUserId)
{
    _botUserId = botUserId;
    _configChanged = true;
    return true;
}

void Processing::addUpdate(const MessageData::Ptr& msgData)
{
    QMutexLocker locker {&_threadLock}; (void) locker;

    //log_debug_m << "Webhook event data: " << data;

    _updates.append(msgData);
    _threadCond.wakeOne();
}

void Processing::addVerifyAdmin(qint64 chatId, qint64 userId, qint32 messageId)
{
    QMutexLocker locker {&_threadLock}; (void) locker;

    if (lst::FindResult fr = _verifyAdmins.findRef(qMakePair(chatId, userId)))
    {
        VerifyAdmin* va = _verifyAdmins.item(fr.index());
        va->messageIds.insert(messageId);
    }
    else
    {
        VerifyAdmin* va = _verifyAdmins.add();
        va->chatId = chatId;
        va->userId = userId;
        va->messageId = messageId;
        _verifyAdmins.sort();
    }
}

void Processing::reloadConfig()
{
    _configChanged = true;
}

void Processing::run()
{
    log_info_m << "Started";

    while (true)
    {
        CHECK_QTHREADEX_STOP
        MessageData::Ptr msgData;

        if (_configChanged)
        {
            _configChanged = false;
            (void) _configChanged;
        }

        { //Block for QMutexLocker
            QMutexLocker locker {&_threadLock}; (void) locker;

            if (_updates.isEmpty())
                _threadCond.wait(&_threadLock, 50);

            // Очистка списка VerifyAdmins
            for (int i = 0; i < _verifyAdmins.count(); ++i)
            {
                VerifyAdmin* va = _verifyAdmins.item(i);
                if (va->timer.elapsed() > 1*60*1000 /*1 мин*/)
                {
                    log_debug_m << log_format("Remove verify admin %?/%?/%?",
                                              va->chatId, va->userId, va->messageId);
                    _verifyAdmins.remove(i--);
                }
            }

            if (_updates.isEmpty())
                continue;

            msgData = _updates.takeFirst();

            for (const TemporaryKey& key : _temporaryNewUsers.keys())
            {
                if (_temporaryNewUsers[key].elapsed() > 20*1000 /*20 сек*/)
                    _temporaryNewUsers.remove(key);
            }
        }
        if (msgData.empty())
            continue;

        Update& update = msgData->update;
        bool isBioMessage = (msgData->bio.userId > 0);

        // Событие обновления прав для бота
        if (update.my_chat_member)
        {
            if (update.my_chat_member->chat)
            {
                // Обновляем информацию о группе и её администраторах
                emit reloadGroup(update.my_chat_member->chat->id, false);
            }
            else
                log_error_m << log_format(
                    u8"\"update_id\":%?. Field my_chat_member->chat is empty",
                    update.update_id);
        }

        // Признак нового пользователя (только что вошел в группу)
        bool isNewUser = false;
        bool joinViaChatFolder = false;

        // Событие обновления прав для админа/пользователя или вступления нового
        // пользователя в группу
        if (update.chat_member)
        {
            bool updateAdmins = false;
            if (update.chat_member->old_chat_member
                && update.chat_member->new_chat_member)
            {
                QString oldStatus = update.chat_member->old_chat_member->status;
                QString newStatus = update.chat_member->new_chat_member->status;

                if ((oldStatus == "member") && (newStatus == "administrator"))
                    updateAdmins = true;

                if ((oldStatus == "administrator") && (newStatus == "member"))
                    updateAdmins = true;

                // Новый пользователь вступил в группу
                if ((oldStatus == "left") && (newStatus == "member"))
                {
                    isNewUser = true;
                    joinViaChatFolder = update.chat_member->via_chat_folder_invite_link;

                    // Всех обманываем и конструируем сообщение
                    Message::Ptr message {new Message};

                    message->message_id = -1;
                    message->from = update.chat_member->from;
                    message->chat = update.chat_member->chat;

                    update.message = message;
                }
            }
            if (updateAdmins)
            {
                if (update.chat_member->chat)
                {
                    // Обновляем информацию о группе и её администраторах
                    emit reloadGroup(update.chat_member->chat->id, false);
                }
                else
                    log_error_m << log_format(
                        u8"\"update_id\":%?. Field chat_member->chat is empty",
                        update.update_id);
            }
        }

        Message::Ptr message = update.message;

        // Не обрабатываем сообщения о покинувших группу участниках
        if (message && message->left_chat_member)
            continue;

        if (message.empty())
        {
            message = update.edited_message;
        }
        if (message.empty())
        {
            log_error_m << log_format(u8"\"update_id\":%?. Message struct is empty",
                                      update.update_id);
            continue;
        }
        if (message->chat.empty())
        {
            log_error_m << log_format(u8"\"update_id\":%?. Chat struct is empty",
                                      update.update_id);
            continue;
        }

        qint64 chatId = message->chat->id;
        qint32 messageId = message->message_id;

        // Удаляем служебные сообщения Телеграм от имени бота
        if (message->from && (_botUserId == message->from->id /*userId*/))
        {
            auto params = tgfunction("deleteMessage");
            params->api["chat_id"] = chatId;
            params->api["message_id"] = messageId;
            params->delay = 200 /*0.2 сек*/;
            emit sendTgCommand(params);
            continue;
        }

        GroupChat::List chats = tbot::groupChats();

        lst::FindResult fr = chats.findRef(chatId);
        if (fr.failed())
        {
            log_warn_m << log_format("Group chat %? not belong to list chats"
                                     " in config. It skipped", chatId);
            continue;
        }

        GroupChat* chat = chats.item(fr.index());
        QSet<qint64> adminIds = chat->adminIds();
        ChatMemberAdministrator::Ptr botInfo = chat->botInfo();

        if (botInfo.empty())
            log_error_m << "Information about bot permissions is not available";

        QString clearText = message->text;
        for (int i = message->entities.count() - 1; i >= 0; --i)
        {
            const MessageEntity& entity = message->entities[i];
            if (entity.type == "url")
                clearText.remove(entity.offset, entity.length);
        }
        clearText = clearText.trimmed();

        if (message->quote)
        {
            QString quoteText = message->quote->text;
            for (int i = message->quote->entities.count() - 1; i >= 0; --i)
            {
                const MessageEntity& entity = message->quote->entities[i];
                if (entity.type == "url")
                    quoteText.remove(entity.offset, entity.length);
            }
            quoteText = quoteText.trimmed();

            if (!quoteText.isEmpty())
            {
                if (clearText.isEmpty())
                    clearText = quoteText;
                else
                    clearText = quoteText + '\n' + clearText;
            }
        }

        QString clearCaption = message->caption;
        for (int i = message->caption_entities.count() - 1; i >= 0; --i)
        {
            const MessageEntity& entity = message->caption_entities[i];
            if (entity.type == "url")
                clearCaption.remove(entity.offset, entity.length);
        }
        clearCaption = clearCaption.trimmed();

        if (!clearCaption.isEmpty())
        {
            if (clearText.isEmpty())
                clearText = clearCaption;
            else
                clearText = clearCaption + '\n' + clearText;
        }

        log_verbose_m << log_format(u8"\"update_id\":%?. Chat: %?. Clear text%?: %?",
                                    update.update_id, chat->name(),
                                    (isBioMessage ? " [BIO]" : ""), clearText);

        if (isBioMessage && !chat->checkBio)
            continue;

        if (!message->media_group_id.isEmpty())
        {
            QMutexLocker locker {&_threadLock}; (void) locker;
            MediaGroup& mg = _mediaGroups[message->media_group_id];
            if (mg.isBad)
            {
                emit adjacentMessageDel(chatId, messageId);

                auto params = tgfunction("deleteMessage");
                params->api["chat_id"] = chatId;
                params->api["message_id"] = messageId;
                params->delay = 200 /*0.2 сек*/;
                emit sendTgCommand(params);
                continue;
            }
            else
            {
                if (mg.chatId == 0)
                    mg.chatId = chatId;

                if (mg.chatId != chatId)
                {
                    break_point
                    log_error_m << "Failed chat id for media group";
                }
                mg.messageIds[messageId] = clearText.trimmed().isEmpty();
            }
        }

        Trigger::Text triggerText;

        //--- Trigger::TextType::Content ---
        triggerText[Trigger::TextType::Content] = clearText.trimmed();

        MessageOrigin::Ptr messageForwardOrigin;
        if (message->external_reply)
            messageForwardOrigin = message->external_reply->origin;

        if (message->forward_origin)
            messageForwardOrigin = message->forward_origin;

        //--- Trigger::TextType::FrwdUserId ---
        if (messageForwardOrigin
            && messageForwardOrigin->type == "user"
            && messageForwardOrigin->sender_user)
        {
            triggerText[Trigger::TextType::FrwdUserId] = messageForwardOrigin->sender_user->id;
        }

        //--- Trigger::TextType::FrwdChatId ---
        if (messageForwardOrigin
            && messageForwardOrigin->type == "chat"
            && messageForwardOrigin->sender_chat)
        {
            triggerText[Trigger::TextType::FrwdChatId] = messageForwardOrigin->sender_chat->id;
        }
        if (messageForwardOrigin
            && messageForwardOrigin->type == "channel"
            && messageForwardOrigin->chat)
        {
            triggerText[Trigger::TextType::FrwdChatId] = messageForwardOrigin->chat->id;
        }

        //--- Trigger::TextType::FileMime ---
        QString filemimeText;
        if (message->audio)
        {
            filemimeText += QString(" %1 %2 %3 %4")
                                   .arg(message->audio->performer)
                                   .arg(message->audio->title)
                                   .arg(message->audio->file_name)
                                   .arg(message->audio->mime_type);
            filemimeText = filemimeText.trimmed();
        }
        if (message->document)
        {
            filemimeText += QString(" %1 %2")
                                   .arg(message->document->file_name)
                                   .arg(message->document->mime_type);
            filemimeText = filemimeText.trimmed();
        }
        if (message->video)
        {
            filemimeText += QString(" %1 %2")
                                   .arg(message->video->file_name)
                                   .arg(message->video->mime_type);
            filemimeText = filemimeText.trimmed();
        }
        triggerText[Trigger::TextType::FileMime] = filemimeText;

        //--- Trigger::TextType::UrlLinks ---
        QString urllinksText;
        auto readEntities = [&urllinksText]
                            (const QString& text, const MessageEntity& entity)
        {
            if (entity.type == "url")
                urllinksText += text.mid(entity.offset, entity.length) + QChar(' ');

            else if (entity.type == "text_link")
                urllinksText += entity.url + QChar(' ');
        };
        for (const MessageEntity& entity : message->caption_entities)
            readEntities(message->caption, entity);

        for (const MessageEntity& entity : message->entities)
            readEntities(message->text, entity);

        triggerText[Trigger::TextType::UrlLinks] = urllinksText.trimmed();
        //---

        auto verifyAdmin = [&]() -> bool
        {
            auto deleteForwardMessage = [&]()
            {
                auto params = tgfunction("deleteMessage");
                params->api["chat_id"] = chatId;
                params->api["message_id"] = messageId;
                params->delay = 200 /*0.2 сек*/;
                emit sendTgCommand(params);
            };

            { //Block for QMutexLocker
                QMutexLocker locker {&_threadLock}; (void) locker;

                qint64 userId = message->from->id;
                lst::FindResult fr = _verifyAdmins.findRef(qMakePair(chatId, userId));
                if (fr.failed())
                    return false;

                VerifyAdmin* va = _verifyAdmins.item(fr.index());
                if (va->messageIds.contains(messageId))
                {
                    deleteForwardMessage();
                    return true;
                }
                if (va->messageId != messageId)
                    return false;
            }

            if (!message->forward_origin)
            {
                log_error_m << log_format(
                    u8"\"update_id\":%?. Field message->forward_origin is empty",
                    update.update_id);
                return false;
            }

            deleteForwardMessage();

            QString botMsg;
            if (message->forward_origin->type == "user")
            {
                if (!message->forward_origin->sender_user)
                {
                    log_error_m << log_format(
                        u8"\"update_id\":%?. Field message->forward_origin->sender_user is empty",
                        update.update_id);
                    return false;
                }

                auto stringUserInfo = [](const User::Ptr& user) -> QString
                {
                    // Формируем строку с описанием пользователя
                    //   Смотри решение с Markdown разметкой тут:
                    //   https://core.telegram.org/bots/api#markdown-style
                    QString str = QString("[%2 %3](tg://user?id=%4)")
                                         .arg(user->first_name)
                                         .arg(user->last_name)
                                         .arg(user->id);

                    if (!user->username.isEmpty())
                    {
                        QString s = QString(" (@%1/%2)").arg(user->username).arg(user->id);
                        str += s.replace("_", "\\_");
                    }
                    else
                        str += QString(" (id: %1)").arg(user->id);

                    return str;
                };

                if (adminIds.contains(message->forward_origin->sender_user->id))
                {
                    botMsg =
                        u8"Верификация администратора."
                        u8"\r\nПользователь %1"
                        u8"\r\nявляется администратором группы";
                }
                else
                {
                    botMsg =
                        u8"Верификация администратора."
                        u8"\r\n❗️❗️❗️ *ВНИМАНИЕ* ❗️❗️❗️"
                        u8"\r\nПользователь %1"
                        u8"\r\n*НЕ* является администратором группы,"
                        u8" возможно это мошенник";
                }
                botMsg = botMsg.arg(stringUserInfo(message->forward_origin->sender_user));
            }
            else if (message->forward_origin->type == "hidden_user")
            {
                botMsg =
                    u8"Верификация администратора."
                    u8"\r\n❗️❗️❗️ *ВНИМАНИЕ* ❗️❗️❗️"
                    u8"\r\nПользователь _%1_ скрыл свои данные,"
                    u8" проверить его принадлежность к администраторам группы *НЕЛЬЗЯ*,"
                    u8" возможно это мошенник";

                botMsg = botMsg.arg(message->forward_origin->sender_user_name);
            }
            else
            {
                log_error_m << log_format(
                    u8"\"update_id\":%?. Unknown field value for message->forward_origin->type",
                    update.update_id);
                return false;
            }

            if (!botMsg.isEmpty())
            {
                auto params = tgfunction("sendMessage");
                params->api["chat_id"] = chatId;
                params->api["text"] = botMsg;
                params->api["parse_mode"] = "Markdown";
                params->delay = 300 /*0.3 сек*/;
                params->messageDel = 15 /*15 сек*/;
                emit sendTgCommand(params);
            }
            return true;
        };

        // Признак сообщения с информацией о новых пользователях
        bool isNewUsersMessage = message->new_chat_members.count();

        QList<User::Ptr> users;
        if (isNewUsersMessage)
        {
            users = message->new_chat_members;
        }
        else if (isNewUser
                 && update.chat_member
                 && update.chat_member->new_chat_member
                 && update.chat_member->new_chat_member->user)
        {
            users.append(update.chat_member->new_chat_member->user);
        }
        else
        {
            users.append(message->from);
        }

        if (isNewUsersMessage || (isBioMessage && msgData->isNewUser))
            isNewUser = true;

        if (chat->removeJoinMessage && isNewUsersMessage && !isBioMessage
            && botInfo && botInfo->can_delete_messages && (messageId > 0))
        {
            // Удаляем сообщение о присоединении нового пользователя к группе
            auto params = tgfunction("deleteMessage");
            params->api["chat_id"] = chatId;
            params->api["message_id"] = messageId;
            params->delay = 100 /*мсек*/;
            emit sendTgCommand(params);
        }

        if (!isNewUsersMessage)
        {
            // Обрабатываем команду бота verifyadmin
            if (verifyAdmin())
                continue;
        }

        auto stringUserInfo = [](const User::Ptr& user) -> QString
        {
            // Формируем строку с описанием пользователя
            //   Смотри решение с Markdown разметкой тут:
            //   https://core.telegram.org/bots/api#markdown-style
            QString str = QString("%1 ➞ [%2 %3](tg://user?id=%4)")
                                 .arg(user->id)
                                 .arg(user->first_name)
                                 .arg(user->last_name)
                                 .arg(user->id);

            if (!user->username.isEmpty())
            {
                QString s = QString(" (@%1)").arg(user->username);
                str += s.replace("_", "\\_");
            }
            return str;
        };

        auto messageText = [message]() -> QString
        {
            QString text = message->text;
            if (!message->caption.isEmpty())
            {
                if (text.isEmpty())
                    text = message->caption;
                else
                    text = message->caption + '\n' + text;
            }
            if (text.length() > 1000)
            {
                text.resize(1000);
                text += u8"…";
            }
            return text;
        };

        auto chopDot = [](QString& s)
        {
            if (!s.isEmpty() && (s[s.count() - 1]) == QChar('.'))
                s.chop(1);
        };

        for (int i = 0; i < users.count(); ++i)
        {
            User::Ptr user = users[i];
            if (user.empty())
            {
                log_error_m << log_format(u8"\"update_id\":%?. User struct is empty",
                                          update.update_id);
                continue;
            }

            // Исключаем двойное срабатывание триггеров для новых пользователей
            if (isNewUser && !isBioMessage)
            {
                QMutexLocker locker {&_threadLock}; (void) locker;

                TemporaryKey temporaryKey {chatId, user->id};
                if (_temporaryNewUsers.contains(temporaryKey))
                {
                    log_verbose_m << log_format(
                        u8"\"update_id\":%?. Chat: %?. Redetect new user %?/%?/@%?/%?. User skipped",
                        update.update_id, chat->name(),
                        user->first_name, user->last_name, user->username, user->id);
                    continue;
                }
                _temporaryNewUsers[temporaryKey] = steady_timer();
            }

            // Проверка пользователя на принадлежность к списку администраторов
            if (chat->skipAdmins && adminIds.contains(user->id))
            {
                log_verbose_m << log_format(
                    u8"\"update_id\":%?. Chat: %?. Triggers skipped, user %?/%?/@%?/%? is admin",
                    update.update_id, chat->name(),
                    user->first_name, user->last_name, user->username, user->id);
                continue;
            }

            auto deteleMessage = [&](Message::Ptr message)
            {
                if (!message->media_group_id.isEmpty())
                {
                    QMutexLocker locker {&_threadLock}; (void) locker;
                    MediaGroup& mg = _mediaGroups[message->media_group_id];

                    mg.isBad = true;
                    for (qint64 msgId : mg.messageIds.keys())
                    {
                        auto params = tgfunction("deleteMessage");
                        params->api["chat_id"] = mg.chatId;
                        params->api["message_id"] = msgId;
                        params->delay = 200 /*0.2 сек*/;
                        emit sendTgCommand(params);
                    }
                    mg.messageIds.clear();
                }
                else
                {
                    auto params = tgfunction("deleteMessage");
                    params->api["chat_id"] = chatId;
                    params->api["message_id"] = messageId;
                    params->delay = 200 /*0.2 сек*/;
                    emit sendTgCommand(params);
                }
            };

            // Обработка сообщения отмеченного администратором как спам
            if (msgData->adminMarkSpam)
            {
                QString botMsg;
                if (botInfo && botInfo->can_delete_messages)
                {
                    log_verbose_m << log_format(
                        u8"\"update_id\":%?. Chat: %?. Delete message marked as spam (message_id: %?)"
                        u8". User %?/%?/@%?/%?",
                        update.update_id, chat->name(), messageId,
                        user->first_name, user->last_name, user->username, user->id);

                    deteleMessage(message);
                }
                else
                {
                    log_warn_m << log_format(
                        u8"\"update_id\":%?. Chat: %?"
                        u8". Bot does not have enough rights to delete message of user %?/%?/@%?/%?",
                        update.update_id, chat->name(),
                        user->first_name, user->last_name, user->username, user->id);

                    botMsg =
                        u8"‼️Бот не смог удалить сообщение пользователя"
                        u8"\r\n%1."
                        u8"\r\nУ бота нет прав на удаление сообщений";

                    auto params = tgfunction("sendMessage");
                    params->api["chat_id"] = chatId;
                    params->api["text"] = botMsg.arg(stringUserInfo(user));
                    params->api["parse_mode"] = "Markdown";
                    params->delay = 500 /*0.5 сек*/;
                    emit sendTgCommand(params);
                }

                // Добавляем сообщение в список идентичных сообщений
                QString ftext = triggerText[Trigger::TextType::Content].toString();
                if (lst::inRange(ftext.length(), 25, 500))
                {
                    auto fuzzyText = data::FuzzyText::Ptr::create();
                    fuzzyText->chatId = chatId;
                    fuzzyText->messageId = messageId;
                    fuzzyText->user = user;
                    fuzzyText->text = ftext;
                    fuzzyText->spam = true;

                    fuzzyText->time = std::time(nullptr);
                    fuzzyText->timeLife = fuzzyText->time + 72*60*60 /*72 часа*/;
                    fuzzyText->messageDel = true;

                    const u32string text32 = fuzzyText->text.toLower().toStdU32String();
                    fuzzyText->fuzzyCache = data::FuzzyText::FuzzyCachePtr::create(text32);

                    fuzzyTexts().add(fuzzyText);
                }

                bool notWhiteUser = true;
                if (chat->whiteUsers.findRef(user->id) || whiteUsers().find(tuple{chatId, user->id}))
                    notWhiteUser = false;

                if (notWhiteUser)
                {
                    if (botInfo && botInfo->can_restrict_members)
                    {
                        log_verbose_m << log_format(
                            u8"\"update_id\":%?. Chat: %?"
                            u8". User %?/%?/@%?/%? excluded from group. User was marked as spammer",
                            update.update_id, chat->name(),
                            user->first_name, user->last_name, user->username, user->id);

                        auto params = tgfunction("banChatMember");
                        params->api["chat_id"] = chatId;
                        params->api["user_id"] = user->id;
                        params->api["until_date"] = qint64(std::time(nullptr));
                        params->api["revoke_messages"] = false;
                        params->delay = 400 /*0.4 сек*/;
                        sendTgCommand(params);

                        botMsg =
                            u8"Бот исключил пользователя из группы"
                            u8"\r\n%1"
                            u8"\r\nПричина: администратор группы отметил сообщение пользователя как спам";

                        auto params2 = tgfunction("sendMessage");
                        params2->api["chat_id"] = chatId;
                        params2->api["text"] = botMsg.arg(stringUserInfo(user));
                        params2->api["parse_mode"] = "Markdown";
                        params2->delay = 500 /*0.5 сек*/;
                        emit sendTgCommand(params2);
                    }
                    else
                    {
                        log_warn_m << log_format(
                            u8"\"update_id\":%?. Chat: %?"
                            u8". Bot does not have enough rights to exclude user %?/%?/@%?/%? from group",
                            update.update_id, chat->name(),
                            user->first_name, user->last_name, user->username, user->id);

                        botMsg =
                            u8"‼️Бот не смог исключить из группы пользователя"
                            u8"\r\n%1."
                            u8"\r\nУ бота нет прав на блокировку пользователей";

                        auto params = tgfunction("sendMessage");
                        params->api["chat_id"] = chatId;
                        params->api["text"] = botMsg.arg(stringUserInfo(user));
                        params->api["parse_mode"] = "Markdown";
                        params->delay = 500 /*0.5 сек*/;
                        emit sendTgCommand(params);
                    }

                    // Добавляем пользователя в спам-список бота
                    spamUsers().add(user->id);

                    User::Ptr admin = msgData->adminMarkSpam;
                    log_verbose_m << log_format(
                        u8"User %? added to list SpamUsers"
                        u8". Chat name/id: %?/%?. Admin: %?/%?/@%?/%?",
                        user->id, chat->name(), chat->id,
                        admin->first_name, admin->last_name, admin->username, admin->id);
                }

                qint64 spamCollectorChatId = 0;
                config::base().getValue("spam_collector.chat_id", spamCollectorChatId);

                // Отправка сообщения в группу-коллектор
                if (spamCollectorChatId)
                {
                    QString botMsg =
                        u8"Группа: %1 ➞ [%2](https://t.me/c/%3)"
                        u8"\r\nАдминистратор: %4"
                        u8"\r\nСпаммер: %5";

                    QString chatName = chat->name();
                    //chatName = chatName.replace("_", "\\_");

                    QString chatIdStr = QString::number(chatId);
                    chatIdStr.remove(0, 4);

                    botMsg = botMsg.arg(chatId).arg(chatName).arg(chatIdStr)
                                   .arg(stringUserInfo(msgData->adminMarkSpam))
                                   .arg(stringUserInfo(user));

                    if (!message->media_group_id.isEmpty())
                    {
                        botMsg += u8"\r\nСообщение-медиагруппа";
                    }

                    auto params = tgfunction("sendMessage");
                    params->api["chat_id"] = spamCollectorChatId;
                    params->api["text"] = botMsg;
                    params->api["parse_mode"] = "Markdown";
                    params->delay = 100 /*0.10 сек*/;
                    params->messageDel = -1;
                    emit sendTgCommand(params);

                    QString text = triggerText[Trigger::TextType::Content].toString();
                    if (text.isEmpty())
                        text = u8"СООБЩЕНИЕ БЕЗ ТЕКСТА";

                    auto params2 = tgfunction("sendMessage");
                    params2->api["chat_id"] = spamCollectorChatId;
                    params2->api["text"] = text;
                    params2->api["parse_mode"] = "HTML";
                    params2->delay = 150 /*0.15 сек*/;
                    params2->messageDel = -1;
                    emit sendTgCommand(params2);

                    auto params3 = tgfunction("sendMessage");
                    params3->api["chat_id"] = spamCollectorChatId;
                    params3->api["text"] = "---";
                    params3->api["parse_mode"] = "HTML";
                    params3->delay = 200 /*0.20 сек*/;
                    params3->messageDel = -1;
                    emit sendTgCommand(params3);
                }
                continue;
            }

            // Проверка пользователя на принадлежность к белому списку группы
            if (chat->whiteUsers.findRef(user->id))
            {
                log_verbose_m << log_format(
                    u8"\"update_id\":%?. Chat: %?. Triggers skipped, user %?/%?/@%?/%? in bot whitelist",
                    update.update_id, chat->name(),
                    user->first_name, user->last_name, user->username, user->id);
                continue;
            }

            // Проверка пользователя на принадлежность к белому админскому списку группы
            if (whiteUsers().find(tuple{chatId, user->id}))
            {
                log_verbose_m << log_format(
                    u8"\"update_id\":%?. Chat: %?. Triggers skipped, user %?/%?/@%?/%? in admit whitelist",
                    update.update_id, chat->name(),
                    user->first_name, user->last_name, user->username, user->id);
                continue;
            }

            // Если пользователь в спам-списке бота - удаляем его сообщение и затем блокируем
            if (spamUsers().find(user->id))
            {
                QString botMsg;
                if (!isNewUser && botInfo && botInfo->can_delete_messages)
                {
                    log_verbose_m << log_format(
                        u8"\"update_id\":%?. Chat: %?"
                        u8". Delete message of user marked as spammer (message_id: %?)"
                        u8". User %?/%?/@%?/%?",
                        update.update_id, chat->name(), messageId,
                        user->first_name, user->last_name, user->username, user->id);

                    deteleMessage(message);
                }
                else
                {
                    log_error_m << u8"The bot does not have rights to delete message"
                                << u8". Chat: " << chat->name();
                }

                if (botInfo && botInfo->can_restrict_members)
                {
                    log_verbose_m << log_format(
                        u8"\"update_id\":%?. Chat: %?"
                        u8". User %?/%?/@%?/%? excluded from group. User was marked as spammer",
                        update.update_id, chat->name(),
                        user->first_name, user->last_name, user->username, user->id);

                    auto params = tgfunction("banChatMember");
                    params->api["chat_id"] = chatId;
                    params->api["user_id"] = user->id;
                    params->api["until_date"] = qint64(std::time(nullptr));
                    params->api["revoke_messages"] = false;
                    params->delay = 400 /*0.4 сек*/;
                    sendTgCommand(params);

                    botMsg =
                        u8"Бот исключил пользователя из группы"
                        u8"\r\n%1"
                        u8"\r\nПричина: пользователь в спам-списке бота";

                    auto params2 = tgfunction("sendMessage");
                    params2->api["chat_id"] = chatId;
                    params2->api["text"] = botMsg.arg(stringUserInfo(user));
                    params2->api["parse_mode"] = "Markdown";
                    params2->delay = 500 /*0.5 сек*/;
                    emit sendTgCommand(params2);
                }
                else
                {
                    log_error_m << u8"The bot does not have rights to ban user"
                                << u8". Chat: " << chat->name();
                }
                continue;
            }

            // Отслеживаем время вступления пользователя в группу
            if (isNewUser && !isBioMessage)
                userJoinTimes().add(chatId, user->id, joinViaChatFolder);

            // Проверка присоединения нового пользователя к группе через ссылку
            // на папку с группами => via a chat folder invite link
            if (isNewUser && joinViaChatFolder
                && (chat->joinViaChatFolder.ban || chat->joinViaChatFolder.restrict_))
            {
                QString botMsg;
                if (botInfo && botInfo->can_restrict_members)
                {
                    log_verbose_m << log_format(
                        u8"\"update_id\":%?. Chat: %?"
                        u8". New user %?/%?/@%?/%? excluded from group"
                        u8". User joined to group via a chat folder invite link",
                        update.update_id, chat->name(),
                        user->first_name, user->last_name, user->username, user->id);

                    auto params = tgfunction("banChatMember");
                    params->api["chat_id"] = chatId;
                    params->api["user_id"] = user->id;
                    params->api["revoke_messages"] = true;

                    if (chat->joinViaChatFolder.ban)
                        params->api["until_date"] = qint64(std::time(nullptr));
                    else
                        params->api["until_date"] = qint64(std::time(nullptr) + 6*60*60 /*6 часов*/);

                    emit sendTgCommand(params);

                    if (chat->joinViaChatFolder.ban)
                    {
                        botMsg =
                            u8"Бот заблокировал пользователя"
                            u8"\r\n%1"
                            u8"\r\nПричина: пользователям запрещено присоединяться к группе "
                            u8"через ссылку на папку с группами (via a chat folder invite link) ➞ VCF.";
                    }
                    else
                    {
                        botMsg =
                            u8"Бот исключил пользователя из группы"
                            u8"\r\n%1"
                            u8"\r\nПричина: пользователям запрещено присоединяться к группе "
                            u8"через ссылку на папку с группами (via a chat folder invite link) ➞ VCF."
                            u8"\r\nПользователь сможет вновь присоединиться к группе через 6 часов";
                    }

                    botMsg = botMsg.arg(stringUserInfo(user));

                    auto params2 = tgfunction("sendMessage");
                    params2->api["chat_id"] = chatId;
                    params2->api["text"] = botMsg;
                    params2->api["parse_mode"] = "Markdown";
                    params2->delay = 500 /*0.5 сек*/;
                    emit sendTgCommand(params2);
                }
                else
                {
                    log_warn_m << log_format(
                        u8"\"update_id\":%?. Chat: %?"
                        u8". New user %?/%?/@%?/%? joined to group via a chat folder invite link"
                        u8". Bot does not have enough rights to exclude user from group",
                        update.update_id, chat->name(),
                        user->first_name, user->last_name, user->username, user->id);

                    botMsg =
                        u8"‼️Бот не смог исключить из группы пользователя"
                        u8"\r\n%1"
                        u8"\r\nприсоединившегося через ссылку на папку с группами "
                        u8"(via a chat folder invite link) ➞ VCF."
                        u8"\r\nУ бота нет прав на блокировку пользователей";

                    botMsg = botMsg.arg(stringUserInfo(user));

                    auto params = tgfunction("sendMessage");
                    params->api["chat_id"] = chatId;
                    params->api["text"] = botMsg;
                    params->api["parse_mode"] = "Markdown";
                    params->delay = 500 /*0.5 сек*/;
                    emit sendTgCommand(params);
                }
                continue;
            }

            if (!isNewUser && !isBioMessage && chat->joinViaChatFolder.mute
                && botInfo && botInfo->can_delete_messages)
            {
                data::UserJoinTime::Ptr ujt = userJoinTimes().find(tuple{chatId, user->id});
                if (ujt && ujt->joinViaChatFolder)
                {
                    log_verbose_m << log_format(
                        u8"\"update_id\":%?. Chat: %?"
                        u8". User %?/%?/@%?/%? joined to group via a chat folder invite link"
                        u8". User is not allowed to post messages",
                        update.update_id, chat->name(),
                        user->first_name, user->last_name, user->username, user->id);

                    auto params = tgfunction("deleteMessage");
                    params->api["chat_id"] = chatId;
                    params->api["message_id"] = messageId;
                    params->delay = 200 /*0.2 сек*/;
                    emit sendTgCommand(params);

                    // Формируем сообщение с идентификатором пользователя
                    QString botMsg = stringUserInfo(user) + " ➞ VCF";

                    // Отправляем сообщение с идентификатором пользователя
                    auto params3 = tgfunction("sendMessage");
                    params3->api["chat_id"] = chatId;
                    params3->api["text"] = botMsg;
                    params3->api["parse_mode"] = "Markdown";
                    params3->delay = 800 /*0.8 сек*/;
                    emit sendTgCommand(params3);

                    if (chat->joinViaChatFolder.reportSpam
                        && botInfo && botInfo->can_restrict_members)
                    {
                        // Отправляем отчет о спаме
                        emit reportSpam(chatId, user);
                    }
                    continue;
                }
            }

            // Проверка на Anti-Raid режим
            if (chat->antiRaid.active && isNewUser && !isBioMessage)
            {
                emit antiRaidUser(chatId, message->from);
                if (chat->antiRaidTurnOn)
                    continue;
            }

            // Признак премиум аккаунта у пользователя
            bool isPremium = user->is_premium;

            //--- Trigger::TextType::UserId ---
            triggerText[Trigger::TextType::UserId] = user->id;

            //--- Trigger::TextType::IsPremium ---
            triggerText[Trigger::TextType::IsPremium] = user->is_premium;

            //--- Trigger::TextType::UserName ---
            QString usernameText = QString(" %1 %2 @%3")
                                          .arg(user->first_name)
                                          .arg(user->last_name)
                                          .arg(user->username);
            usernameText = usernameText.trimmed();

            if (messageForwardOrigin
                && messageForwardOrigin->type == "user"
                && messageForwardOrigin->sender_user
                && !adminIds.contains(messageForwardOrigin->sender_user->id)
                && !chat->whiteUsers.findRef(messageForwardOrigin->sender_user->id))
            {
                usernameText += QString(" %1 %2 @%3")
                                       .arg(messageForwardOrigin->sender_user->first_name)
                                       .arg(messageForwardOrigin->sender_user->last_name)
                                       .arg(messageForwardOrigin->sender_user->username);
                usernameText = usernameText.trimmed();
            }
            if (messageForwardOrigin
                && messageForwardOrigin->type == "chat"
                && messageForwardOrigin->sender_chat)
            {
                usernameText += QString(" %1 %2 %3 @%4")
                                       .arg(messageForwardOrigin->sender_chat->title)
                                       .arg(messageForwardOrigin->sender_chat->first_name)
                                       .arg(messageForwardOrigin->sender_chat->last_name)
                                       .arg(messageForwardOrigin->sender_chat->username);
                usernameText = usernameText.trimmed();
            }
            if (messageForwardOrigin
                && messageForwardOrigin->type == "channel"
                && messageForwardOrigin->chat)
            {
                usernameText += QString(" %1 %2 %3 @%4")
                                       .arg(messageForwardOrigin->chat->title)
                                       .arg(messageForwardOrigin->chat->first_name)
                                       .arg(messageForwardOrigin->chat->last_name)
                                       .arg(messageForwardOrigin->chat->username);
                usernameText = usernameText.trimmed();
            }
            if (message->sender_chat)
            {
                usernameText += QString(" %1 %2 %3 @%4")
                                       .arg(message->sender_chat->title)
                                       .arg(message->sender_chat->first_name)
                                       .arg(message->sender_chat->last_name)
                                       .arg(message->sender_chat->username);
                usernameText = usernameText.trimmed();
            }
            if (message->personal_chat)
            {
                usernameText += QString(" %1 %2 %3 @%4")
                                       .arg(message->personal_chat->title)
                                       .arg(message->personal_chat->first_name)
                                       .arg(message->personal_chat->last_name)
                                       .arg(message->personal_chat->username);
                usernameText = usernameText.trimmed();
                triggerText[Trigger::TextType::PersChatId] = message->personal_chat->id;
            }
            if (message->via_bot)
            {
                usernameText += QString(" %1 %2 @%3")
                                       .arg(message->via_bot->first_name)
                                       .arg(message->via_bot->last_name)
                                       .arg(message->via_bot->username);
                usernameText = usernameText.trimmed();
            }
            triggerText[Trigger::TextType::UserName] = usernameText;
            //---

            auto deleteMessageTrg = [&](Trigger* trigger) -> bool
            {
                if (!message->media_group_id.isEmpty())
                {
                    QMutexLocker locker {&_threadLock}; (void) locker;
                    MediaGroup& mg = _mediaGroups[message->media_group_id];

                    if (dynamic_cast<TriggerEmptyText*>(trigger))
                    {
                        // Если на момент срабатывания триггера TriggerEmptyText
                        // не все сообщения в медиагруппе пустые - выходим из функции
                        for (qint64 msgId : mg.messageIds.keys())
                            if (!mg.messageIds[msgId])
                                return false;
                    }

                    mg.isBad = true;
                    for (qint64 msgId : mg.messageIds.keys())
                    {
                        emit adjacentMessageDel(mg.chatId, msgId);

                        auto params = tgfunction("deleteMessage");
                        params->api["chat_id"] = mg.chatId;
                        params->api["message_id"] = msgId;
                        params->delay = 200 /*0.2 сек*/;
                        emit sendTgCommand(params);
                    }
                    mg.messageIds.clear();
                }
                else
                {
                    emit adjacentMessageDel(chatId, messageId);

                    auto params = tgfunction("deleteMessage");
                    params->api["chat_id"] = chatId;
                    params->api["message_id"] = messageId;
                    params->delay = 200 /*0.2 сек*/;
                    emit sendTgCommand(params);
                }

                // Отправляем в Телеграм сообщение с описанием причины удаления сообщения
                QString botMsg =
                    u8"Бот удалил сообщение"
                    u8"\r\n---"
                    u8"\r\n%1"
                    u8"\r\n---"
                    u8"%2"
                    u8"\r\nПричина удаления сообщения"
                    u8"%3%4."
                    u8"\r\nТриггер: %5";

                QString msgText = (isBioMessage)
                                  ? msgData->bio.messageOrigin
                                  : messageText();

                QString bioText;
                if (isBioMessage)
                    bioText = u8"\r\nBIO: " + message->text;

                QString reasonMessage = trigger->activationReasonMessage;
                chopDot(reasonMessage);

                botMsg = botMsg.arg(msgText)
                               .arg(bioText)
                               .arg(reasonMessage)
                               .arg(isBioMessage ? u8" [в BIO]" : u8"")
                               .arg(trigger->name);

                botMsg.replace("+", "&#43;");
                botMsg.replace("<", "&#60;");
                botMsg.replace(">", "&#62;");

                if (!trigger->description.isEmpty())
                    botMsg += QString(" (%1)").arg(trigger->description);

                auto params2 = tgfunction("sendMessage");
                params2->api["chat_id"] = chatId;
                params2->api["text"] = botMsg;
                params2->api["parse_mode"] = "HTML";
                params2->delay = 500 /*0.5 сек*/;
                emit sendTgCommand(params2);

                // Формируем сообщение с идентификатором пользователя
                botMsg = stringUserInfo(user);

                // Отправляем сообщение с идентификатором пользователя
                auto params3 = tgfunction("sendMessage");
                params3->api["chat_id"] = chatId;
                params3->api["text"] = botMsg;
                params3->api["parse_mode"] = "Markdown";
                params3->delay = 800 /*0.8 сек*/;
                emit sendTgCommand(params3);

                if (TriggerTimeLimit* trg = dynamic_cast<TriggerTimeLimit*>(trigger))
                    if (!trg->messageInfo.isEmpty())
                    {
                        QTime timeBegin = !trg->activationTime.begin.isNull()
                                          ? trg->activationTime.begin
                                          : trg->activationTime.hint;

                        QTime timeEnd   = !trg->activationTime.end.isNull()
                                          ? trg->activationTime.end
                                          : trg->activationTime.hint;

                        QString message = trg->messageInfo;
                        message.replace("{begin}", timeBegin.toString("HH:mm"))
                               .replace("{end}",   timeEnd.toString("HH:mm"));

                        auto params = tgfunction("sendMessage");
                        params->api["chat_id"] = chatId;
                        params->api["text"] = message;
                        params->api["parse_mode"] = "HTML";
                        params->delay = 1.2*1000 /*1.2 сек*/;
                        params->messageDel = 3*60 /*3 мин*/;
                        emit sendTgCommand(params);
                    }

                return true;
            };

            auto banUserTrg = [&](Trigger* trigger) -> bool
            {
                if (isNewUser)
                {
                    if (trigger->newUserBan || trigger->immediatelyBan)
                    {
                        log_verbose_m << log_format(
                            u8"\"update_id\":%?. Chat: %?. Ban new user %?/%?/@%?/%?",
                            update.update_id, chat->name(),
                            user->first_name, user->last_name, user->username, user->id);

                        auto params = tgfunction("banChatMember");
                        params->api["chat_id"] = chatId;
                        params->api["user_id"] = user->id;
                        params->api["until_date"] = qint64(std::time(nullptr));
                        params->api["revoke_messages"] = true;
                        params->delay = 200 /*0.2 сек*/;
                        emit sendTgCommand(params);

                        // Отправляем в Телеграм сообщение с описанием причины
                        // блокировки пользователя
                        QString botMsg =
                            u8"Бот заблокировал пользователя"
                            u8"\r\n%1"
                            u8"\r\n---"
                            u8"\r\nПричина блокировки"
                            u8"%2%3."
                            u8"\r\nТриггер: %4";

                        QString reasonMessage = trigger->activationReasonMessage;
                        reasonMessage.replace("_", "\\_");
                        chopDot(reasonMessage);

                        QString triggerName = trigger->name;
                        triggerName.replace("_", "\\_");

                        botMsg = botMsg.arg(stringUserInfo(user))
                                       .arg(reasonMessage)
                                       .arg(isBioMessage ? u8" \\[в BIO]" : u8"")
                                       .arg(triggerName);

                        // botMsg.replace("+", "&#43;");
                        // botMsg.replace("<", "&#60;");
                        // botMsg.replace(">", "&#62;");

                        if (!trigger->description.isEmpty())
                        {
                            QString s = QString(" (%1)").arg(trigger->description);
                            botMsg += s.replace("[", "\\[");
                        }

                        auto params2 = tgfunction("sendMessage");
                        params2->api["chat_id"] = chatId;
                        params2->api["text"] = botMsg;
                        params2->api["parse_mode"] = "Markdown";
                        params2->delay = 500 /*0.5 сек*/;
                        emit sendTgCommand(params2);

                        return true;
                    }
                    else
                    {
                        log_verbose_m << log_format(
                            u8"\"update_id\":%?. Chat: %?. Skipped new user %?/%?/@%?/%?",
                            update.update_id, chat->name(),
                            user->first_name, user->last_name, user->username, user->id);
                    }
                }
                else
                {
                    if (trigger->immediatelyBan
                        || (isPremium && chat->premiumBan && trigger->premiumBan))
                    {
                        auto params = tgfunction("banChatMember");
                        params->api["chat_id"] = chatId;
                        params->api["user_id"] = user->id;
                        params->api["until_date"] = qint64(std::time(nullptr));
                        params->api["revoke_messages"] = true;
                        params->delay = 3*1000 /*3 сек*/;
                        emit sendTgCommand(params);

                        return true;
                    }
                    else if (trigger->reportSpam)
                    {
                        bool sendReportSpam = true;
                        if (!message->media_group_id.isEmpty()
                            && dynamic_cast<TriggerEmptyText*>(trigger))
                        {
                            QMutexLocker locker {&_threadLock}; (void) locker;

                            // Не отправляем отчет о спаме если на момент срабатывания
                            // триггера TriggerEmptyText не все сообщения в медиагруппе
                            // пустые
                            const MediaGroup& mg = _mediaGroups[message->media_group_id];
                            for (qint64 msgId : mg.messageIds.keys())
                                if (!mg.messageIds[msgId])
                                {
                                    sendReportSpam = false;
                                    break;
                                }
                        }
                        if (sendReportSpam)
                        {
                            // Отправляем отчет о спаме
                            emit reportSpam(chatId, user);
                        }
                    }
                }
                return false;
            };

            bool messageDeleted = false;
            bool userBanned = false;

            for (Trigger* trigger : chat->triggers)
            {
                if (!trigger->active)
                {
                    log_verbose_m << log_format(
                        u8"\"update_id\":%?. Chat: %?. Trigger '%?' skipped, it not active",
                        update.update_id, chat->name(), trigger->name);
                    continue;
                }

                // Для анализа новых пользователей используются следующие триггеры:
                // TriggerRegexp, TriggerBlackUser, TriggerBigId
                bool newUserAllowedTrigger = dynamic_cast<TriggerRegexp*>(trigger)
                                             || dynamic_cast<TriggerBlackUser*>(trigger)
                                             || dynamic_cast<TriggerBigId*>(trigger);
                if (isNewUser && !newUserAllowedTrigger)
                    continue;

                if (isBioMessage && !trigger->checkBio)
                    continue;

                if (!isBioMessage && trigger->onlyBio)
                    continue;

                // Проверка пользователя на принадлежность к списку администраторов
                if (trigger->skipAdmins && adminIds.contains(user->id))
                {
                    log_verbose_m << log_format(
                        u8"\"update_id\":%?. Chat: %?. Trigger '%?' skipped, user %?/%?/@%?/%? is admin",
                        update.update_id, chat->name(), trigger->name,
                        user->first_name, user->last_name, user->username, user->id);
                    continue;
                }

                // Проверка пользователя на принадлежность к белому списку триггера
                if (trigger->whiteUsers.contains(user->id))
                {
                    log_verbose_m << log_format(
                        u8"\"update_id\":%?. Chat: %?. Trigger '%?' skipped, user %?/%?/@%?/%? in trigger whitelist",
                        update.update_id, chat->name(), trigger->name,
                        user->first_name, user->last_name, user->username, user->id);
                    continue;
                }

                bool triggerActive = trigger->isActive(update, chat, triggerText);

                if (trigger->inverse)
                    triggerActive = !triggerActive;

                if (!triggerActive)
                    continue;

                // Если триггер активирован, то запускаем механизмы удаления сообщения
                // и бана пользователя

                if (botInfo && botInfo->can_delete_messages)
                {
                    if (!isNewUser)
                    {
                        log_verbose_m << log_format(
                            u8"\"update_id\":%?. Chat: %?. Delete message (message_id: %?), user %?/%?/@%?/%?",
                            update.update_id, chat->name(), messageId,
                            user->first_name, user->last_name, user->username, user->id);

                        messageDeleted = deleteMessageTrg(trigger);
                    }
                }
                else
                {
                    log_error_m << u8"The bot does not have rights to delete message"
                                << u8". Chat: " << chat->name();
                }

                if (botInfo && botInfo->can_restrict_members)
                {
                    userBanned = banUserTrg(trigger);
                }
                else
                {
                    log_error_m << u8"The bot does not have rights to ban user"
                                << u8". Chat: " << chat->name();
                }

                break;
            }

            // Отправляем запрос на получение BIO
            if (chat->checkBio
                && !isBioMessage && !messageDeleted && !userBanned)
            {
                auto params = tgfunction("getChat");
                params->api["chat_id"] = user->id;
                params->delay = 200 /*0.2 сек*/;
                params->bio.userId = user->id;
                params->bio.chatId = chatId;
                params->bio.updateId = update.update_id;
                params->bio.messageId = messageId;
                params->bio.mediaGroupId = message->media_group_id;
                params->bio.messageOrigin = messageText().trimmed();
                params->isNewUser = isNewUser;
                emit sendTgCommand(params);
            }

            // Ограничение нового пользователя по признаку VCF (via a chat folder invite link)
            if (isNewUser && !isBioMessage && !userBanned && joinViaChatFolder)
            {
                QString botMsg;
                if (chat->joinViaChatFolder.mute)
                {
                    if (botInfo && botInfo->can_restrict_members)
                    {
                        random_device rd;
                        mt19937 generator {rd()};
                        uniform_int_distribution<> distribution {30*60 /*30 мин*/, 3*60*60 /*3 часа*/};

                        // Псевдослучайное время блокировки (в секундах)
                        int restrictTime = distribution(generator);

                        log_verbose_m << log_format(
                            u8"\"update_id\":%?. Chat: %?"
                            u8". New user %?/%?/@%?/%? restricted/mute to %? min"
                            u8". User joined to group via a chat folder invite link",
                            update.update_id, chat->name(),
                            user->first_name, user->last_name, user->username, user->id,
                            restrictTime / 60);

                        ChatPermissions chatPermissions;
                        QByteArray permissions = chatPermissions.toJson();

                        auto params = tgfunction("restrictChatMember");
                        params->api["chat_id"] = chatId;
                        params->api["user_id"] = user->id;
                        params->api["until_date"] = qint64(std::time(nullptr)) + restrictTime;
                        params->api["permissions"] = permissions;
                        params->api["use_independent_chat_permissions"] = false;
                        sendTgCommand(params);

                        botMsg =
                            u8"Бот ограничил пользователя"
                            u8"\r\n%1 на %2 минут(ы)"
                            u8"\r\nПричина: пользователь присоединился к группе "
                            u8"через ссылку на папку с группами (via a chat folder invite link) "
                            u8"➞ VCF";

                        botMsg = botMsg.arg(stringUserInfo(user)).arg(restrictTime / 60);

                        auto params2 = tgfunction("sendMessage");
                        params2->api["chat_id"] = chatId;
                        params2->api["text"] = botMsg;
                        params2->api["parse_mode"] = "Markdown";
                        params2->delay = 500 /*0.5 сек*/;
                        emit sendTgCommand(params2);
                    }
                    else
                    {
                        log_warn_m << log_format(
                            u8"\"update_id\":%?. Chat: %?"
                            u8". New user %?/%?/@%?/%? joined to group via a chat folder invite link"
                            u8". Bot does not have enough rights to restrict/mute user",
                            update.update_id, chat->name(),
                            user->first_name, user->last_name, user->username, user->id);

                        botMsg =
                            u8"‼️Бот не смог ограничить пользователя"
                            u8"\r\n%1"
                            u8"\r\nприсоединившегося через ссылку на папку с группами "
                            u8"(via a chat folder invite link) ➞ VCF."
                            u8"\r\nУ бота нет прав на блокировку/ограничение пользователей";

                        botMsg = botMsg.arg(stringUserInfo(user));

                        auto params = tgfunction("sendMessage");
                        params->api["chat_id"] = chatId;
                        params->api["text"] = botMsg;
                        params->api["parse_mode"] = "Markdown";
                        params->delay = 500 /*0.5 сек*/;
                        emit sendTgCommand(params);
                    }
                }
                else
                {
                    // Отправляем сообщение о вступившем в группу пользователе
                    // через ссылку на папку с группами
                    botMsg =
                        u8"Пользователь %1 присоединился к группе "
                        u8"через ссылку на папку с группами (via a chat folder invite link) "
                        u8"➞ VCF";

                    botMsg = botMsg.arg(stringUserInfo(user));

                    auto params = tgfunction("sendMessage");
                    params->api["chat_id"] = chatId;
                    params->api["text"] = botMsg;
                    params->api["parse_mode"] = "Markdown";
                    params->delay = 100 /*0.1 сек*/;
                    emit sendTgCommand(params);
                }
            }

            if (isNewUser && !isBioMessage && !userBanned
                && (!joinViaChatFolder || !chat->joinViaChatFolder.mute))
            {
                // Ограничение пользователя на два и более  часа,  если  он
                // в течении одной минуты подключается к нескольким группам
                emit restrictNewUser(chatId, user->id, chat->newUserMute);
            }

            // Проверка на идентичные сообщения
            if (!isNewUser && !isBioMessage && !messageDeleted /*&& !userBanned*/)
            {
                auto fuzzyFunc = [&]()
                {
                    qint64 spamCollectorChatId = 0;
                    config::base().getValue("spam_collector.chat_id", spamCollectorChatId);

                    QString text = triggerText[Trigger::TextType::Content].toString();
                    if (!lst::inRange(text.length(), 25, 500))
                        return;

                    auto fuzzyText = data::FuzzyText::Ptr::create();
                    fuzzyText->chatId = chatId;
                    fuzzyText->messageId = messageId;
                    fuzzyText->user = user;
                    fuzzyText->text = text;

                    fuzzyText->time = std::time(nullptr);
                    fuzzyText->timeLife = fuzzyText->time + 1*60*60 /*1 час*/;

                    const u32string text32 = fuzzyText->text.toLower().toStdU32String();
                    fuzzyText->fuzzyCache = data::FuzzyText::FuzzyCachePtr::create(text32);

                    // Получение списка идентичных сообщений
                    data::FuzzyText::List list = fuzzyTexts().textSimilarity(fuzzyText);

                    fuzzyTexts().add(fuzzyText);

                    bool spamMessage = false;
                    for (data::FuzzyText* ft : list)
                        if (ft->spam)
                        {
                            spamMessage = true;
                            break;
                        }

                    // Найдено идентичное сообщение отмеченное администратором как спам
                    if (spamMessage)
                    {
                        if (botInfo && botInfo->can_delete_messages)
                        {
                            log_verbose_m << log_format(
                                u8"Delete identical spam-message (message_id: %?)"
                                u8". Chat: %?, user %?/%?/@%?/%?. Text: %?",
                                messageId, chat->name(),
                                user->first_name, user->last_name, user->username, user->id,
                                fuzzyText->text);

                            fuzzyText->timeLife = fuzzyText->time + 15*24*60*60 /*15 суток*/;
                            fuzzyText->messageDel = true;
                            fuzzyTexts().setChangeFlag();

                            auto params = tgfunction("deleteMessage");
                            params->api["chat_id"] = chatId;
                            params->api["message_id"] = messageId;
                            params->delay = 100 /*мсек*/;
                            emit sendTgCommand(params);

                            QString botMsg =
                                u8"Бот удалил сообщение"
                                u8"\r\n---"
                                u8"\r\n%1"
                                u8"\r\n---"
                                u8"\r\nПричина: подозрение на распространение спам-сообщений";

                            botMsg = botMsg.arg(fuzzyText->text);

                            botMsg.replace("+", "&#43;");
                            botMsg.replace("<", "&#60;");
                            botMsg.replace(">", "&#62;");

                            auto params2 = tgfunction("sendMessage");
                            params2->api["chat_id"] = chatId;
                            params2->api["text"] = botMsg;
                            params2->api["parse_mode"] = "HTML";
                            params2->delay = 200 /*мсек*/;
                            emit sendTgCommand(params2);
                        }

                        // Блокировка пользователя на 10 часов
                        if (botInfo && botInfo->can_restrict_members)
                        {
                            auto params = tgfunction("banChatMember");
                            params->api["chat_id"] = chatId;
                            params->api["user_id"] = user->id;
                            params->api["revoke_messages"] = true;
                            params->api["until_date"] = qint64(std::time(nullptr) + 10*60*60 /*10 часов*/);
                            emit sendTgCommand(params);
                        }

                        // Отправка сообщения в группу-коллектор
                        if (spamCollectorChatId)
                        {
                            QString botMsg =
                                u8"Подозрение на распространение спам-сообщений"
                                u8"\r\nГруппа: %1 ➞ [%2](https://t.me/c/%3)"
                                u8"\r\nСпаммер: %4";

                            //QString chatName = chat->name();
                            //chatName = chatName.replace("_", "\\_");

                            QString chatIdStr = QString::number(chatId);
                            chatIdStr.remove(0, 4);

                            botMsg = botMsg.arg(chatId).arg(chat->name()).arg(chatIdStr)
                                           .arg(stringUserInfo(user));

                            // if (!message->media_group_id.isEmpty())
                            // {
                            //     botMsg += u8"\r\nСообщение-медиагруппа";
                            // }

                            auto params = tgfunction("sendMessage");
                            params->api["chat_id"] = spamCollectorChatId;
                            params->api["text"] = botMsg;
                            params->api["parse_mode"] = "Markdown";
                            params->delay = 100 /*мсек*/;
                            params->messageDel = -1;
                            emit sendTgCommand(params);

                            auto params2 = tgfunction("sendMessage");
                            params2->api["chat_id"] = spamCollectorChatId;
                            params2->api["text"] = fuzzyText->text;
                            params2->api["parse_mode"] = "HTML";
                            params2->delay = 150 /*мсек*/;
                            params2->messageDel = -1;
                            emit sendTgCommand(params2);

                            auto params3 = tgfunction("sendMessage");
                            params3->api["chat_id"] = spamCollectorChatId;
                            params3->api["text"] = "---";
                            params3->api["parse_mode"] = "HTML";
                            params3->delay = 200 /*мсек*/;
                            params3->messageDel = -1;
                            emit sendTgCommand(params3);
                        }
                    } // if (spamMessage)

                    if (list.empty())
                        return;

                    fuzzyText->add_ref();
                    list.add(fuzzyText);

                    for (int k = 0; k < list.count(); ++k)
                    {
                        data::FuzzyText* ft = list.item(k);

                        QString chatName;
                        ChatMemberAdministrator::Ptr botInfoFt;
                        if (GroupChat* chat = chats.findItem(&ft->chatId))
                        {
                            chatName = chat->name();
                            botInfoFt = chat->botInfo();
                        }

                        if (chatName.isEmpty())
                            chatName = QString::number(ft->chatId);

                        // Увеличиваем время жизни текста
                        qint64 newTimeLife = ft->time + 72*60*60 /*72 часа*/;
                        qint64 curTimeLife = ft->timeLife.load(std::memory_order_relaxed);
                        ft->timeLife = std::max(newTimeLife, curTimeLife);

                        data::UserJoinTime::Ptr ujt =
                            userJoinTimes().find(tuple{ft->chatId, ft->user->id});
                         if (!ujt)
                             continue;

                         qint64 diffTime = std::abs(ujt->time - std::time(nullptr));

                         // Если пользователь в группе более 120 часов, то не удаляем
                         // идентичное сообщение
                         if (diffTime > 120*60*60)
                             continue;

                        if (!ft->messageDel)
                        {
                            ft->messageDel = true;
                            fuzzyTexts().setChangeFlag();

                            if (botInfoFt && botInfoFt->can_delete_messages)
                            {
                                log_verbose_m << log_format(
                                    u8"Delete identical message (message_id: %?). Chat: %?, user %?/%?/@%?/%?"
                                    u8". Text: %?",
                                    ft->messageId, chatName, ft->user->first_name, ft->user->last_name,
                                    ft->user->username, ft->user->id, ft->text);

                                auto params = tgfunction("deleteMessage");
                                params->api["chat_id"] = ft->chatId;
                                params->api["message_id"] = ft->messageId;
                                params->delay = k * 200 /*мсек*/;
                                emit sendTgCommand(params);

                                QString botMsg =
                                    u8"Бот удалил сообщение"
                                    u8"\r\n---"
                                    u8"\r\n%1"
                                    u8"\r\n---"
                                    u8"\r\nПричина: подозрение на распространение идентичных сообщений";

                                botMsg = botMsg.arg(ft->text);

                                botMsg.replace("+", "&#43;");
                                botMsg.replace("<", "&#60;");
                                botMsg.replace(">", "&#62;");

                                auto params2 = tgfunction("sendMessage");
                                params2->api["chat_id"] = ft->chatId;
                                params2->api["text"] = botMsg;
                                params2->api["parse_mode"] = "HTML";
                                params2->delay = k * 200 + 100 /*мсек*/;
                                emit sendTgCommand(params2);

                                // Отправляем отчет о спаме
                                emit reportSpam(ft->chatId, ft->user);
                            }
                        }
                    }

                    if (data::FuzzyText* ft = list.last())
                    {
                        // Отправка сообщения в группу-коллектор
                        if (spamCollectorChatId)
                        {
                            QString botMsg =
                                u8"Подозрение на распространение идентичных сообщений"
                                u8"\r\nГруппа: %1 ➞ [%2](https://t.me/c/%3)"
                                u8"\r\nСпаммер: %4";

                            QString chatName;
                            if (GroupChat* chat = chats.findItem(&ft->chatId))
                                chatName = chat->name();

                            if (chatName.isEmpty())
                                chatName = QString::number(ft->chatId);

                            //QString chatName = chat->name();
                            //chatName = chatName.replace("_", "\\_");

                            QString chatIdStr = QString::number(ft->chatId);
                            chatIdStr.remove(0, 4);

                            botMsg = botMsg.arg(ft->chatId).arg(chatName).arg(chatIdStr)
                                           .arg(stringUserInfo(ft->user));

                            // if (!message->media_group_id.isEmpty())
                            // {
                            //     botMsg += u8"\r\nСообщение-медиагруппа";
                            // }

                            auto params = tgfunction("sendMessage");
                            params->api["chat_id"] = spamCollectorChatId;
                            params->api["text"] = botMsg;
                            params->api["parse_mode"] = "Markdown";
                            params->delay = 100 /*0.10 сек*/;
                            params->messageDel = -1;
                            emit sendTgCommand(params);

                            auto params2 = tgfunction("sendMessage");
                            params2->api["chat_id"] = spamCollectorChatId;
                            params2->api["text"] = ft->text;
                            params2->api["parse_mode"] = "HTML";
                            params2->delay = 150 /*0.15 сек*/;
                            params2->messageDel = -1;
                            emit sendTgCommand(params2);

                            auto params3 = tgfunction("sendMessage");
                            params3->api["chat_id"] = spamCollectorChatId;
                            params3->api["text"] = "---";
                            params3->api["parse_mode"] = "HTML";
                            params3->delay = 200 /*0.20 сек*/;
                            params3->messageDel = -1;
                            emit sendTgCommand(params3);
                        }
                    }
                };
                fuzzyFunc();
            }

            // Проверка на Anti-Raid режим
            if (chat->antiRaid.active && chat->antiRaidTurnOn
                && !isBioMessage && !messageDeleted && !userBanned)
            {
                emit antiRaidMessage(chatId, user->id, messageId);
            }

        } // for (int i = 0; i < users.count(); ++i)

        //--- Мониторинг скрытого тегирования пользователей ---
        QList<QPair<qint32 /*offset*/, qint32 /*unicode*/>> textMentions;
        for (const MessageEntity& entity : message->entities)
        {
            if (entity.type != "text_mention")
                continue;

            qint64 usrId = (entity.user) ? entity.user->id : 0;
            if (adminIds.contains(usrId) && (entity.length == 1))
                if (entity.offset < message->text.length())
                {
                    QChar ch = message->text[entity.offset];
                    textMentions.append({entity.offset, qint32(ch.unicode())});
                }
        }
        if (!textMentions.isEmpty())
        {
            log_debug_m << log_format(
                u8"\"update_id\":%?. Non print mention symbols {offset, unicode}: %?",
                update.update_id, textMentions);
        }

        { //Block for QMutexLocker
            QMutexLocker locker {&_threadLock}; (void) locker;
            for (const QString& key : _mediaGroups.keys())
            {
                const MediaGroup& mg = _mediaGroups[key];
                if (mg.timer.elapsed() > 1*60*60*1000 /*1 час*/)
                {
                    log_debug_m << "Remove media group: " << key;
                    _mediaGroups.remove(key);
                }
            }
        }

    } // while (true)

    log_info_m << "Stopped";
}

} // namespace tbot
