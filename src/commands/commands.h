/*****************************************************************************
  В модуле представлен список идентификаторов команд для коммуникации между
  клиентской и серверной частями приложения.
  В данном модуле представлен список команд персональный для этого приложения.

  Требование надежности коммуникаций: однажды назначенный идентификатор коман-
  ды не должен более меняться.
*****************************************************************************/

#pragma once

#include "pproto/commands/base.h"
#include "rapidfuzz/fuzz.hpp"
#include "compare.h"
#include "tele_data.h"

namespace pproto {
namespace command {

//----------------------------- Список команд --------------------------------

/**
  Команда авторизации для slave-бота
*/
DECLARE_PPROTO_COMMAND(SlaveAuth)

/**
  Cинхронизация конфигурации для slave-бота
*/
DECLARE_PPROTO_COMMAND(ConfSync)

/**
  Cинхронизация списка групп для триггеров timelimit
*/
DECLARE_PPROTO_COMMAND(TimelimitSync)

/**
  Cинхронизация списка пользовательских триггеров
*/
DECLARE_PPROTO_COMMAND(UserTriggerSync)

/**
  Синхронизация списка отложенного удаления сообщений
*/
DECLARE_PPROTO_COMMAND(DeleteDelaySync)

/**
  Синхронизация нового элемента для списка отложенного удаления сообщений
*/
DECLARE_PPROTO_COMMAND(DeleteDelayAdd)

/**
  Синхронизация удаленного элемента для списка отложенного удаления сообщений
*/
DECLARE_PPROTO_COMMAND(DeleteDelayRemove)

/**
  Синхронизация списка с датой вступления пользователей в группу
*/
DECLARE_PPROTO_COMMAND(UserJoinTimeSync)

/**
  Синхронизация списка белых пользователей
*/
DECLARE_PPROTO_COMMAND(WhiteUserSync)

/**
  Синхронизация списка спам-пользователей
*/
DECLARE_PPROTO_COMMAND(SpamUserSync)

/**
  Использование бота дублера для ускорения очистки группы после raid-атаки
*/
DECLARE_PPROTO_COMMAND(AntiRaidUsersBan)

} // namespace command

//---------------- Структуры данных используемые в сообщениях ----------------

namespace data {

using namespace std;

struct ConfSync : Data<&command::ConfSync,
                        Message::Type::Answer,
                        Message::Type::Event>
{
    // Конфигурация групп master-бота (config-файл)
    QString config;

    J_SERIALIZE_MAP_ONE( "config", config )
};

struct TimelimitSync : Data<&command::TimelimitSync,
                             Message::Type::Command,
                             Message::Type::Answer,
                             Message::Type::Event>
{
    qint64 timemark = {0};
    QSet<qint64> chats;

    J_SERIALIZE_BEGIN
        J_SERIALIZE_MAP_ITEM( "timemark", timemark )
        J_SERIALIZE_MAP_ITEM( "chats"   , chats    )
    J_SERIALIZE_END
};

struct UserTrigger
{
    qint64 chatId = {0};

    struct Item
    {
        QList<QString> keys; // Наименования/ключи пользовательского триггера
        QString text; // Текст триггера

        struct Compare
        {
            int operator() (const Item* item1, const Item* item2) const {
                if (item1->keys.isEmpty() || item2->keys.isEmpty())
                    return -1;
                return item1->keys[0].compare(item2->keys[0], Qt::CaseInsensitive);
            }
            int operator() (const QString* key, const Item* item2) const {
                QStringList keys {item2->keys};
                return (keys.contains(*key, Qt::CaseInsensitive)) ? 0 : -1;
            }
        };
        typedef lst::List<Item, Compare> List;

        J_SERIALIZE_BEGIN
            J_SERIALIZE_MAP_ITEM( "keys", keys )
            J_SERIALIZE_MAP_ITEM( "text", text )
        J_SERIALIZE_END
    };
    Item::List items;

    UserTrigger() = default;
    UserTrigger& operator= (UserTrigger&&) = default;

    UserTrigger(const UserTrigger& ut)
    {
        chatId = ut.chatId;
        items.assign(ut.items);
    }

    typedef lst::List<UserTrigger, CompareChat<UserTrigger>> List;

    J_SERIALIZE_BEGIN
        J_SERIALIZE_MAP_ITEM( "chat_id", chatId )
        J_SERIALIZE_MAP_ITEM( "items"  , items  )
    J_SERIALIZE_END
};

struct UserTriggerSync : Data<&command::UserTriggerSync,
                               Message::Type::Command,
                               Message::Type::Answer,
                               Message::Type::Event>
{
    qint64 timemark = {0};
    UserTrigger::List triggers;

    J_SERIALIZE_BEGIN
        J_SERIALIZE_MAP_ITEM( "timemark", timemark )
        J_SERIALIZE_MAP_ITEM( "triggers", triggers )
    J_SERIALIZE_END
};

struct DeleteDelay : clife_base
{
    qint64 chatId = {0};
    qint32 messageId = {0};
    qint64 deleteTime = {0}; // Время UTC в миллисекундах

    typedef CompareChatMsg<DeleteDelay>  DeleteDelayCompare;
    typedef clife_alloc_ref<DeleteDelay> DeleteDelayAlloc;
    typedef lst::List<DeleteDelay, DeleteDelayCompare, DeleteDelayAlloc> List;

    J_SERIALIZE_BEGIN
        J_SERIALIZE_MAP_ITEM( "chat_id"    , chatId     )
        J_SERIALIZE_MAP_ITEM( "message_id" , messageId  )
        J_SERIALIZE_MAP_ITEM( "delete_time", deleteTime )
    J_SERIALIZE_END
};

struct DeleteDelayAdd : DeleteDelay, Data<&command::DeleteDelayAdd,
                                           Message::Type::Command,
                                           Message::Type::Event>
{};

struct DeleteDelayRemove : DeleteDelay, Data<&command::DeleteDelayRemove,
                                              Message::Type::Command,
                                              Message::Type::Event>
{};

struct DeleteDelaySync : Data<&command::DeleteDelaySync,
                               Message::Type::Command,
                               Message::Type::Event>
{
    //qint64 timemark = {0};
    DeleteDelay::List items;

    //bool master = {true};

    J_SERIALIZE_BEGIN
      //J_SERIALIZE_MAP_ITEM( "timemark", timemark )
        J_SERIALIZE_MAP_ITEM( "items"   , items    )
      //J_SERIALIZE_MAP_OPT ( "master"  , master   )
    J_SERIALIZE_END
};

struct UserJoinTime : clife_base
{
    typedef clife_ptr<UserJoinTime> Ptr;

    qint64 chatId = {0};
    qint64 userId = {0};

    // Время вступления пользователя в группу (в секундах)
    qint64 time = {0};

    // Признак присоединения нового пользователя к группе через ссылку
    // на папку с группами => via a chat folder invite link
    bool joinViaChatFolder = {false};

    typedef lst::List<UserJoinTime, CompareChatUser<UserJoinTime>, clife_alloc_ref<UserJoinTime>> List;

    J_SERIALIZE_BEGIN
        J_SERIALIZE_MAP_ITEM( "c", chatId            )
        J_SERIALIZE_MAP_ITEM( "u", userId            )
        J_SERIALIZE_MAP_ITEM( "t", time              )
        J_SERIALIZE_MAP_OPT ( "j", joinViaChatFolder )
    J_SERIALIZE_END
};

// Вспомогательная структура для сериализации списка UserJoinTime
struct UserJoinTimeSerialize
{
    UserJoinTime::List items;
    J_SERIALIZE_MAP_ONE( "items", items )
};

struct UserJoinTimeSync : Data<&command::UserJoinTimeSync,
                                Message::Type::Command,
                                Message::Type::Answer,
                                Message::Type::Event>
{
    qint64 timemark = {0};
    UserJoinTime::List items;

    J_SERIALIZE_BEGIN
        J_SERIALIZE_MAP_ITEM( "timemark", timemark )
        J_SERIALIZE_MAP_ITEM( "items"   , items    )
    J_SERIALIZE_END
};

struct WhiteUser : clife_base
{
    typedef clife_ptr<WhiteUser> Ptr;

    qint64 chatId = {0};
    qint64 userId = {0};

    // Краткая информация о пользователе
    QString info;

    // Администратор добавивший пользователя в белый список
    tbot::User::Ptr admin;

    // Время когда пользователь был добавлен в белый список (в Unix time)
    qint64 time = {0};

    typedef lst::List<WhiteUser, CompareChatUser<WhiteUser>, clife_alloc_ref<WhiteUser>> List;

    J_SERIALIZE_BEGIN
        J_SERIALIZE_MAP_ITEM( "chat_id", chatId )
        J_SERIALIZE_MAP_ITEM( "user_id", userId )
        J_SERIALIZE_MAP_ITEM( "info"   , info   )
        J_SERIALIZE_MAP_ITEM( "admin"  , admin  )
        J_SERIALIZE_MAP_ITEM( "time"   , time   )
    J_SERIALIZE_END
};

// Вспомогательная структура для сериализации списка WhiteUser
struct WhiteUserSerialize
{
    WhiteUser::List items;
    J_SERIALIZE_MAP_ONE( "items", items )
};

struct WhiteUserSync : Data<&command::WhiteUserSync,
                             Message::Type::Command,
                             Message::Type::Answer,
                             Message::Type::Event>
{
    qint64 timemark = {0};
    WhiteUser::List items;

    J_SERIALIZE_BEGIN
        J_SERIALIZE_MAP_ITEM( "timemark", timemark )
        J_SERIALIZE_MAP_ITEM( "items"   , items    )
    J_SERIALIZE_END
};

struct SpamUser : clife_base
{
    typedef clife_ptr<SpamUser> Ptr;

    qint64 userId = {0};

    // Время когда пользователь был добавлен в спам-список (в Unix time)
    qint64 time = {0};

    typedef lst::List<SpamUser, CompareUser<SpamUser>, clife_alloc_ref<SpamUser>> List;

    J_SERIALIZE_BEGIN
        J_SERIALIZE_MAP_ITEM( "u", userId )
        J_SERIALIZE_MAP_ITEM( "t", time   )
    J_SERIALIZE_END
};

// Вспомогательная структура для сериализации списка SpamUser
struct SpamUserSerialize
{
    SpamUser::List items;
    J_SERIALIZE_MAP_ONE( "items", items )
};

struct SpamUserSync : Data<&command::SpamUserSync,
                            Message::Type::Command,
                            Message::Type::Answer,
                            Message::Type::Event>
{
    qint64 timemark = {0};
    SpamUser::List items;

    J_SERIALIZE_BEGIN
        J_SERIALIZE_MAP_ITEM( "timemark", timemark )
        J_SERIALIZE_MAP_ITEM( "items"   , items    )
    J_SERIALIZE_END
};

struct FuzzyText : clife_base
{
    typedef clife_ptr<FuzzyText> Ptr;

    qint64 chatId = {0};
    qint32 messageId = {0};

    // Информация о пользователе
    tbot::User::Ptr user;

    // Текст сообщения
    QString text;

    // Признак спам-сообщения, устанавливается в TRUE если администратор
    // отметил сообщение как спам
    bool spam = {false};

    // Время получения сообщения (в Unix time)
    qint64 time = {0};

    // Время жизни структуры FuzzyText в списке
    atomic<qint64> timeLife = {0};

    // Определяет, что телеграм-сообщение было удалено
    atomic<bool> messageDel = {false};

    typedef rapidfuzz::fuzz::CachedRatio<char32_t> FuzzyCache;
    typedef simple_ptr<FuzzyCache> FuzzyCachePtr;

    FuzzyCachePtr fuzzyCache;

    typedef lst::List<FuzzyText, CompareChatMsg<FuzzyText>, clife_alloc_ref<FuzzyText>> List;

    J_SERIALIZE_BEGIN
        J_SERIALIZE_MAP_ITEM( "chat_id"     , chatId     )
        J_SERIALIZE_MAP_ITEM( "message_id"  , messageId  )
        J_SERIALIZE_MAP_ITEM( "user"        , user       )
        J_SERIALIZE_MAP_ITEM( "text"        , text       )
        J_SERIALIZE_MAP_ITEM( "spam"        , spam       )
        J_SERIALIZE_MAP_ITEM( "time"        , time       )
        J_SERIALIZE_MAP_ITEM( "time_life"   , timeLife   )
        J_SERIALIZE_MAP_ITEM( "message_del" , messageDel )
    J_SERIALIZE_END
};

// Вспомогательная структура для сериализации списка FuzzyText
struct FuzzyTextSerialize
{
    FuzzyText::List items;
    J_SERIALIZE_MAP_ONE( "items", items )
};

struct AntiRaidUsersBan : Data<&command::AntiRaidUsersBan,
                                Message::Type::Command>
{
    qint64 chatId = {0};
    tbot::User::Ptr user;

    J_SERIALIZE_BEGIN
        J_SERIALIZE_MAP_ITEM( "chat_id", chatId )
        J_SERIALIZE_MAP_ITEM( "user",    user   )
    J_SERIALIZE_END
};

struct AntiRaidUsersBanA : Data<&command::AntiRaidUsersBan,
                                 Message::Type::Answer>
{
    qint64 chatId = {0};
    qint64 userId = {0};

    J_SERIALIZE_BEGIN
        J_SERIALIZE_MAP_ITEM( "chat_id", chatId )
        J_SERIALIZE_MAP_ITEM( "user_id", userId )
    J_SERIALIZE_END
};

} // namespace data
} // namespace pproto
