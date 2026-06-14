#pragma once

#include <algorithm>
#include <format>
#include <functional>
#include <memory>
#include <typeindex>
#include <typeinfo>
#include <unordered_map>
#include <vector>

enum class ServiceLifetime
{
    Scoped,
    Singleton,
    Transient
};

class ServiceProvider;

struct ServiceDescriptor
{
    std::type_index type;
    std::shared_ptr<void> instance;
    std::function<std::shared_ptr<void>(ServiceProvider &)> factory;
    ServiceLifetime lifetime;
};

class ServiceCollection
{
public:
    void Add(ServiceDescriptor serviceDescriptor)
    {
        _services.emplace(serviceDescriptor.type, std::move(serviceDescriptor));
    }

    auto Find(std::type_index type) -> ServiceDescriptor *
    {
        auto it = _services.find(type);
        return it != _services.end() ? &it->second : nullptr;
    }

private:
    std::unordered_map<std::type_index, ServiceDescriptor> _services;
};

template <typename Factory>
concept ServiceFactoryWithProvider = std::invocable<Factory, ServiceProvider &> && requires {
    typename std::invoke_result_t<Factory, ServiceProvider &>::element_type;
};

template <typename Factory>
concept ServiceFactoryWithoutProvider = !std::invocable<Factory, ServiceProvider &> && std::invocable<Factory> &&
                                        requires { typename std::invoke_result_t<Factory>::element_type; };

template <typename Factory>
concept ServiceFactory = ServiceFactoryWithProvider<Factory> || ServiceFactoryWithoutProvider<Factory>;

class ServiceCollectionBuilder
{
public:
    template <typename T>
    ServiceCollectionBuilder &AddSingleton(std::shared_ptr<T> instance)
    {
        _serviceCollection->Add(ServiceDescriptor{
            .type = std::type_index(typeid(T)),
            .instance = std::static_pointer_cast<void>(instance),
            .factory = nullptr,
            .lifetime = ServiceLifetime::Singleton,
        });
        return *this;
    }

    template <typename Factory>
        requires ServiceFactory<Factory>
    ServiceCollectionBuilder &AddSingleton(Factory &&factory)
    {
        addFactory<Factory>(std::forward<Factory>(factory), ServiceLifetime::Singleton);
        return *this;
    }

    template <typename Factory>
        requires ServiceFactory<Factory>
    ServiceCollectionBuilder &AddScoped(Factory &&factory)
    {
        addFactory(std::forward<Factory>(factory), ServiceLifetime::Scoped);
        return *this;
    }

    template <typename Factory>
        requires ServiceFactory<Factory>
    ServiceCollectionBuilder &AddTransient(Factory &&factory)
    {
        addFactory(std::forward<Factory>(factory), ServiceLifetime::Transient);
        return *this;
    }

    template <typename T, typename... Args>
    ServiceCollectionBuilder &AddSingleton(Args &&...args)
    {
        _serviceCollection->Add(ServiceDescriptor{
            .type = std::type_index(typeid(T)),
            .instance = nullptr,
            .factory = createFactory<T>(std::forward<Args>(args)...),
            .lifetime = ServiceLifetime::Singleton,
        });
        return *this;
    }

    template <typename T, typename... Args>
    ServiceCollectionBuilder &AddScoped(Args &&...args)
    {
        _serviceCollection->Add(ServiceDescriptor{
            .type = std::type_index(typeid(T)),
            .instance = nullptr,
            .factory = createFactory<T>(std::forward<Args>(args)...),
            .lifetime = ServiceLifetime::Scoped,
        });
        return *this;
    }

    template <typename T, typename... Args>
    ServiceCollectionBuilder &AddTransient(Args &&...args)
    {
        _serviceCollection->Add(ServiceDescriptor{
            .type = std::type_index(typeid(T)),
            .instance = nullptr,
            .factory = createFactory<T>(std::forward<Args>(args)...),
            .lifetime = ServiceLifetime::Transient,
        });

        return *this;
    }

    std::shared_ptr<ServiceCollection> BuildServiceCollection()
    {
        return _serviceCollection;
    }

    std::shared_ptr<ServiceProvider> BuildServiceProvider()
    {
        return std::make_shared<ServiceProvider>(_serviceCollection);
    }

protected:
    template <typename Factory>
        requires ServiceFactory<Factory>
    void addFactory(Factory &&factory, ServiceLifetime lifetime)
    {

        if constexpr (std::is_invocable_v<Factory, ServiceProvider &>)
        {

            using T = std::invoke_result_t<Factory, ServiceProvider &>::element_type;

            _serviceCollection->Add(ServiceDescriptor{
                .type = std::type_index(typeid(T)),
                .instance = nullptr,
                .factory = [factory = std::forward<Factory>(factory)](ServiceProvider &serviceProvider)
                    -> std::shared_ptr<void>
                { return std::static_pointer_cast<void>(factory(serviceProvider)); },
                .lifetime = lifetime,
            });
        }
        else if constexpr (std::is_invocable_v<Factory>)
        {
            using T = std::invoke_result_t<Factory>::element_type;

            _serviceCollection->Add(ServiceDescriptor{
                .type = std::type_index(typeid(T)),
                .instance = nullptr,
                .factory = [factory = std::forward<Factory>(factory)](ServiceProvider &) -> std::shared_ptr<void>
                {
                    return std::static_pointer_cast<void>(factory());
                },
                .lifetime = lifetime,
            });
        }
        else
        {
            static_assert(false, "Factory must be callable with ServiceProvider& or without no arguments");
        }
    }

    template <typename T, typename... Args>
    auto createFactory(Args &&...args)
    {
        using StoredTuple = std::tuple<std::decay_t<Args>...>;
        StoredTuple stored_args{std::forward<Args>(args)...};
        return [stored_args](ServiceProvider &serviceProvider) -> std::shared_ptr<void>
        {
            return std::apply(
                [&serviceProvider](auto &&...unpacked) -> std::shared_ptr<void>
                {
                    if constexpr (std::is_constructible_v<T, ServiceProvider &, std::decay_t<Args>...>)
                    {
                        return std::make_shared<T>(serviceProvider, std::forwared<decltype(unpacked)>(unpacked)...);
                    }
                    else
                    {
                        return std::make_shared<T>(std::forwared<decltype(unpacked)>(unpacked)...);
                    }
                },
                stored_args);
        };
    }

private:
    std::shared_ptr<ServiceCollection> _serviceCollection = std::make_shared<ServiceCollection>();
};

class ServiceScope
{
public:
    std::shared_ptr<ServiceProvider> ServiceProvider;
};

class ServiceProvider
{
public:
    explicit ServiceProvider(std::shared_ptr<ServiceCollection> serviceCollection)
        : _serviceCollection(serviceCollection)
    {
    }

    template <typename T>
    std::shared_ptr<T> GetService()
    {
        auto index = std::type_index(typeid(T));

        auto serviceDescriptor = _serviceCollection->Find(index);
        if (!serviceDescriptor)
            throw std::runtime_error(std::format("Missing service declaration for {}", index.name()));

        if (serviceDescriptor->instance)
            return std::static_pointer_cast<T>(serviceDescriptor->instance);

        if (serviceDescriptor->lifetime == ServiceLifetime::Scoped)
        {
            auto it = _scoped.find(index);
            if (it != _scoped.end())
            {
                return std::static_pointer_cast<T>(it->second);
            }
        }

        if (serviceDescriptor->factory)
        {
            if (std::find(_resolved.begin(), _resolved.end(), index) != _resolved.end())
            {
                std::string cycle;
                for (auto edge : _resolved)
                {
                    if (!cycle.empty())
                        cycle += " -> ";
                    cycle += edge.name();
                }
                cycle += " -> ";
                cycle += index.name();
                throw std::runtime_error(std::format("Dependency cycle detected: {}", cycle));
            }

            try
            {
                _resolved.push_back(index);
                auto instance = serviceDescriptor->factory(*this);
                _resolved.pop_back();

                if (!instance)
                    throw std::runtime_error(std::format("Unable to create service of type {}", index.name()));
                else if (serviceDescriptor->lifetime == ServiceLifetime::Singleton)
                    serviceDescriptor->instance = instance;
                else if (serviceDescriptor->lifetime == ServiceLifetime::Scoped)
                    _scoped.emplace(index, instance);
                return std::static_pointer_cast<T>(instance);
            }
            catch (...)
            {
                _resolved.pop_back();
                throw;
            }
        }

        throw std::runtime_error(std::format("Unable to create service of type {}", index.name()));
    }

    ServiceScope CreateScope()
    {
        return ServiceScope{.ServiceProvider = std::make_shared<ServiceProvider>(_serviceCollection)};
    }

private:
    std::shared_ptr<ServiceCollection> _serviceCollection;
    std::unordered_map<std::type_index, std::shared_ptr<void>> _scoped;
    std::vector<std::type_index> _resolved;
};
